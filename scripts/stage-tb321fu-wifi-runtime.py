#!/usr/bin/env python3
"""Build 4K-signed unixnu-wpa_supplicant (macos27) and stage TB321FU Kirby WCN7850 firmware."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = HERE.parents[1]
UNIXNU = DEVICE.parent
ATH12K_REF = UNIXNU / "refs/Ath12kWifi"
ATH12K = DEVICE / ".cache/Ath12kWifi-work"
STAGED_WCN = UNIXNU / "vendor_blobs/staged/wcn7850"
RADIO = DEVICE / ".cache/radio-184"

FIRMWARE_SOURCES = {
    "amss.bin": ("amss20.bin",),
    "m3.bin": ("phy_ucode20.elf",),
    "board.bin": ("bdwlan_prc_kirby.elf",),
    "regdb.bin": ("regdb.bin",),
}


def resolve_wifi_blob(dst_name: str) -> Path:
    for fname in FIRMWARE_SOURCES[dst_name]:
        for base_dir in (STAGED_WCN, RADIO):
            cand = base_dir / fname
            if cand.is_file():
                return cand
    expected = STAGED_WCN / FIRMWARE_SOURCES[dst_name][0]
    raise SystemExit(
        f"Missing Kirby WCN7850 firmware blob for {dst_name}: {expected}\n"
        f"Run `python3 scripts/extract-tb321fu-blobs.py --serial <DEVICE_SERIAL>` "
        f"(or `--stock-image-dir <9008_Tool/image>`) first."
    )


def sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)

    fw_dir = out / "firmware/ath12k/WCN7850/hw2.0"
    bin_dir = out / "bin"
    etc_dir = out / "etc/wifi"
    daemons_dir = out / "Library/LaunchDaemons"
    for d in (fw_dir, bin_dir, etc_dir, daemons_dir):
        shutil.rmtree(d, ignore_errors=True)
        d.mkdir(parents=True, exist_ok=True)

    fw_hashes = {}
    for dst_name in FIRMWARE_SOURCES:
        src_path = resolve_wifi_blob(dst_name)
        dst = fw_dir / dst_name
        shutil.copyfile(src_path, dst)
        fw_hashes[dst_name] = {"bytes": dst.stat().st_size, "sha256": sha(dst)}

    if not (ATH12K / ".git").exists():
        subprocess.run(["git", "clone", str(ATH12K_REF), str(ATH12K)], check=True)
    if not (ATH12K / "out/source-identity.json").is_file():
        subprocess.run([sys.executable, str(ATH12K / "tools/fetch-sources.py")], check=True)

    # Patch working-copy userspace/driver_sheng.c deterministically from clean ref so
    # generation transitions & scan watchdogs can NEVER wedge wpa_s->scanning / scan_work.
    ds_ref = (ATH12K_REF / "userspace/driver_sheng.c").read_text()
    ds_patches = (
        (
            "  int closing, failed, drain_scheduled;\n};",
            "  int closing, failed, drain_scheduled, scan_active, iface_disabled;\n};\n"
            "static void sheng_scan_timeout(void *context, void *unused);",
        ),
        (
            "  return sheng_rpc(driver, &b, &reply);\n}\nstatic struct wpa_scan_results *sheng_scan_results",
            "  int rc = sheng_rpc(driver, &b, &reply);\n"
            "  if (!rc) {\n"
            "    driver->scan_active = 1;\n"
            "    eloop_cancel_timeout(sheng_scan_timeout, driver, NULL);\n"
            "    eloop_register_timeout(15, 0, sheng_scan_timeout, driver, NULL);\n"
            "  }\n"
            "  return rc;\n}\n"
            "static void sheng_scan_timeout(void *context, void *unused)\n{\n"
            "  struct sheng_driver *driver = context;\n"
            "  (void)unused;\n"
            "  if (driver->closing || driver->failed || !driver->scan_active) return;\n"
            "  driver->scan_active = 0;\n"
            "  wpa_printf(MSG_WARNING, \"sheng: scan watchdog expired, aborting wedged scan\");\n"
            "  union wpa_event_data aborted;\n"
            "  os_memset(&aborted, 0, sizeof(aborted));\n"
            "  aborted.scan_info.aborted = 1;\n"
            "  wpa_supplicant_event(driver->context, EVENT_SCAN_RESULTS, &aborted);\n"
            "}\n"
            "static struct wpa_scan_results *sheng_scan_results",
        ),
        (
            "  if (frontend) {\n"
            "    if (view->header.generation < driver->generation) return;\n"
            "    driver->generation = view->header.generation;\n"
            "    nw_control_client_generation(driver->client, driver->generation);\n"
            "    if (operation != NW_CONTROL_SCAN_REQUEST) driver->join_frequency = 0;\n"
            "    if (operation == NW_CONTROL_JOIN_REQUEST) {\n"
            "      u32 frequency = sheng_value(view, NW_CONTROL_ATTR_FREQUENCY, 0);\n"
            "      if (frequency >= 2412 && frequency <= 7125) driver->join_frequency = frequency;\n"
            "    }\n"
            "    nw_supplicant_request(driver->context, view);\n"
            "    return;\n"
            "  }",
            "  if (frontend) {\n"
            "    if (view->header.generation < driver->generation) return;\n"
            "    int gen_changed = view->header.generation > driver->generation;\n"
            "    driver->generation = view->header.generation;\n"
            "    nw_control_client_generation(driver->client, driver->generation);\n"
            "    if (gen_changed) {\n"
            "      eloop_cancel_timeout(sheng_scan_timeout, driver, NULL);\n"
            "      driver->scan_active = 0;\n"
            "      os_memset(driver->bssid, 0, ETH_ALEN);\n"
            "      if (!driver->iface_disabled) {\n"
            "        wpa_supplicant_event(driver->context, EVENT_INTERFACE_DISABLED, NULL);\n"
            "        driver->iface_disabled = 1;\n"
            "      }\n"
            "      union wpa_event_data aborted;\n"
            "      os_memset(&aborted, 0, sizeof(aborted));\n"
            "      aborted.scan_info.aborted = 1;\n"
            "      wpa_supplicant_event(driver->context, EVENT_SCAN_RESULTS, &aborted);\n"
            "      int keep_disabled = (operation == NW_CONTROL_POWER_REQUEST &&\n"
            "                           sheng_value(view, NW_CONTROL_ATTR_OPERSTATE, 1) == 0);\n"
            "      if (!keep_disabled) {\n"
            "        driver->iface_disabled = 0;\n"
            "        wpa_supplicant_event(driver->context, EVENT_INTERFACE_ENABLED, NULL);\n"
            "      }\n"
            "    }\n"
            "    if (operation != NW_CONTROL_SCAN_REQUEST) driver->join_frequency = 0;\n"
            "    if (operation == NW_CONTROL_JOIN_REQUEST) {\n"
            "      u32 frequency = sheng_value(view, NW_CONTROL_ATTR_FREQUENCY, 0);\n"
            "      if (frequency >= 2412 && frequency <= 7125) driver->join_frequency = frequency;\n"
            "    }\n"
            "    nw_supplicant_request(driver->context, view);\n"
            "    return;\n"
            "  }",
        ),
        (
            "  case NW_CONTROL_SCAN_DONE:\n"
            "    event.scan_info.aborted = view->header.status != NW_CONTROL_OK;\n"
            "    wpa_supplicant_event(driver->context, EVENT_SCAN_RESULTS, &event); break;",
            "  case NW_CONTROL_SCAN_DONE:\n"
            "    eloop_cancel_timeout(sheng_scan_timeout, driver, NULL);\n"
            "    driver->scan_active = 0;\n"
            "    event.scan_info.aborted = view->header.status != NW_CONTROL_OK;\n"
            "    wpa_supplicant_event(driver->context, EVENT_SCAN_RESULTS, &event); break;",
        ),
        (
            "  eloop_unregister_read_sock(nw_control_client_fd(driver->client));\n"
            "  eloop_cancel_timeout(sheng_drain, driver, NULL);\n  sheng_release(driver);",
            "  eloop_unregister_read_sock(nw_control_client_fd(driver->client));\n"
            "  eloop_cancel_timeout(sheng_scan_timeout, driver, NULL);\n"
            "  eloop_cancel_timeout(sheng_drain, driver, NULL);\n  sheng_release(driver);",
        ),
    )
    ds_patched = ds_ref
    for old, new in ds_patches:
        if ds_patched.count(old) != 1:
            raise SystemExit(f"driver_sheng.c patch anchor failed: {old[:60]!r}")
        ds_patched = ds_patched.replace(old, new, 1)
    (ATH12K / "userspace/driver_sheng.c").write_text(ds_patched)
    # Remove stale compiled object so build-supplicant.py always recompiles patched driver_sheng.c
    for stale in (ATH12K / "out/wpa-macos").rglob("driver_sheng.o"):
        stale.unlink(missing_ok=True)
    subprocess.run([sys.executable, str(ATH12K / "tools/build-supplicant.py"), "--target", "macos"], check=True)
    binary = bin_dir / "unixnu-wpa_supplicant"
    shutil.copy2(ATH12K / "out/wpa-macos/bin/wpa_supplicant", binary)
    binary.chmod(0o755)
    ent = out / "entitlements.plist"
    ent.write_bytes(plistlib.dumps({}, fmt=plistlib.FMT_XML))
    subprocess.run(
        [
            "codesign",
            "--force",
            "--sign",
            "-",
            "--pagesize",
            "4096",
            "--identifier",
            "org.unixnu.wifi.supplicant",
            "--entitlements",
            str(ent),
            str(binary),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(binary)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(binary)],
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m:
        raise SystemExit("No CDHash on signed unixnu-wpa_supplicant")

    (etc_dir / "wpa_supplicant.conf").write_text("# Managed via native Wi-Fi control channel\nap_scan=1\n")
    job = {
        "Label": "org.unixnu.wifi.supplicant",
        "ProgramArguments": [
            "/private/var/ngpu/bin/unixnu-wpa_supplicant",
            "-Dsheng",
            "-ien0",
            "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf",
            "-q",
            "-s",
        ],
        "RunAtLoad": True,
        "KeepAlive": True,
        "ThrottleInterval": 3,
        "UserName": "root",
        "Umask": 0o77,
        "ProcessType": "Interactive",
    }
    (daemons_dir / "org.unixnu.wifi.supplicant.plist").write_bytes(plistlib.dumps(job, fmt=plistlib.FMT_XML))

    report = {
        "supplicant_cdhash": m.group(1),
        "supplicant_sha256": sha(binary),
        "firmware": fw_hashes,
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
