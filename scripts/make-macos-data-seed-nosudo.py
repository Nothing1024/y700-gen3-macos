#!/usr/bin/env python3
"""Zero-sudo macOS 27.3 APFS Data seed builder for TB321FU unattended mode.

Builds a packed DBRDISK1 Data seed (grown to --gib GiB, default 13 GiB for TB321FU's 32 GiB sda17)
from the read-only IPSW OS disk image without requiring host root/sudo:
  1. Attaches both the read-only OS image and temporary APFS scratch/seed images with `-owners off`
     so mode-0600 template files (e.g. dslocal admin.plist) are readable and copyable as an
     unprivileged macOS user.
  2. Performs the exact template deduplication of make-macos-data-seed.py (READONLY bundle directory
     symlinks + KEEP real files), writes .AppleSetupDone, SetupAssistant.managed.plist, local admin
     account `unixnu` (uid 501, gid 20, SALTED-SHA512-PBKDF2), home directory with `.skipbuddy`,
     auto-login (`com.apple.loginwindow.plist` + `/private/etc/kcpassword`), and uncompressed BGRA
     CoreAnimation preferences (`CAEnableDeepFramebuffer=false`, `CAEnableFramebufferCompression=false`,
     `CAEnableIOSurfaceCompression=false`).
  3. Stamps the configured Data volume UUID (`AAE66178-60A1-48DC-A0E7-A5579A5E11E0`) across all APFS
     volume superblocks (`APSB`) with Fletcher-64 checksums, packs `DBRDISK1`, and grows to `--gib`.
  4. On first target boot (`data-reset=1`), `Tb321fuWatchdogPolicy.c` fixes top-level root directory
     ownership before `launchd` PID 1 execs, and `apfs_boot_util_tb321fu.c` (`mount-phase-1`, UID 0,
     `RequireSuccess=true`) restores 100% authentic Apple UIDs/GIDs/modes directly from the mounted
     `/` `/System/Library/Templates/Data` before any daemon starts.
"""
from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import uuid

HERE = Path(__file__).resolve()
DEVICE = HERE.parents[1]
UNIXNU_CORE = DEVICE.parent / "refs/UniXNU"
sys.path.insert(0, str(UNIXNU_CORE / "drivers/DarwinBoot/Test"))
import packed_ramdisk  # noqa: E402

TEMPLATE = "System/Library/Templates/Data"
KEEP = (
    "private/",
    "Users/",
    "Library/Preferences/",
    "Library/Keychains/",
    "Library/Apple/System/Library/Extensions/",
    "Library/Apple/System/Library/LaunchAgents/",
    "Library/Apple/System/Library/LaunchDaemons/",
    "Library/Apple/System/Library/Receipts/",
    "Library/Apple/System/Library/InstallerSandboxes/",
)
DSLOCAL = "private/var/db/dslocal/nodes/Default"
SETUP_SKIP = "Library/Managed Preferences/com.apple.SetupAssistant.managed.plist"
LOGINWINDOW_PREFS = "Library/Preferences/com.apple.loginwindow.plist"
KCPASSWORD = "private/etc/kcpassword"
KEYBOARD_TYPE = "Library/Preferences/com.apple.keyboardtype.plist"
USER_TEMPLATE = "Library/User Template"
KCPASSWORD_KEY = bytes.fromhex("7d895223d2bcddeaa3b91f")
SETUP_SKIP_ITEMS = [
    "Accessibility", "AdditionalPrivacySettings", "Appearance", "AppleID", "AppStore",
    "Biometric", "Diagnostics", "DisplayTone", "EnableLockdownMode", "FileVault",
    "iCloudDiagnostics", "iCloudStorage", "Intelligence", "Location", "OSShowcase",
    "Privacy", "Restore", "Safety", "ScreenTime", "Siri", "SoftwareUpdate",
    "TermsOfAddress", "TextSize", "TOS", "TouchIDPrompt", "UnlockWithWatch",
    "Wallpaper", "Welcome",
]
READONLY = (
    "Library/Apple/Library",
    "Library/Apple/usr",
    "Library/Apple/System/Library/CoreServices",
    "Library/Apple/System/Library/PrivateFrameworks",
    "Library/Application Support/Apple",
    "Library/Documentation",
    "Library/WebServer",
)
DEFAULT_UUID = uuid.UUID("AAE66178-60A1-48DC-A0E7-A5579A5E11E0")


@contextlib.contextmanager
def os_mount_nosudo(image: Path):
    with tempfile.TemporaryDirectory(prefix="tb321fu-macos-os-") as td:
        point = Path(td) / "os"
        point.mkdir()
        attached = plistlib.loads(subprocess.check_output([
            "hdiutil", "attach", "-readonly", "-nobrowse", "-noverify", "-noautofsck",
            "-owners", "off", "-mountpoint", str(point), "-plist", str(image),
        ]))
        dev = attached["system-entities"][0]["dev-entry"]
        try:
            yield point
        finally:
            subprocess.run(["hdiutil", "detach", dev], check=False, capture_output=True)
            subprocess.run(["hdiutil", "detach", "-force", dev], check=False, capture_output=True)


@contextlib.contextmanager
def new_volume_nosudo(path: Path, size: str):
    subprocess.run([
        "hdiutil", "create", "-size", size, "-layout", "NONE", "-fs", "APFS",
        "-volname", "Data", "-type", "UDTO", str(path),
    ], check=True, stdout=subprocess.DEVNULL)
    cdr = path if path.exists() else path.with_suffix(path.suffix + ".cdr")
    if cdr != path and cdr.exists():
        cdr.replace(path)
    mount = path.with_suffix(".mount")
    mount.mkdir()
    attached = plistlib.loads(subprocess.check_output([
        "hdiutil", "attach", "-nobrowse", "-owners", "off",
        "-mountpoint", str(mount), "-plist", str(path),
    ]))
    dev = attached["system-entities"][0]["dev-entry"]
    try:
        yield mount
    finally:
        subprocess.run(["hdiutil", "detach", dev], check=True, capture_output=True)


def copy_template_nosudo(template: Path, mount: Path) -> list[str]:
    res = subprocess.run(["ditto", "--noqtn", str(template), str(mount)], stderr=subprocess.PIPE, text=True)
    deferred: list[str] = []
    if res.returncode != 0:
        for line in res.stderr.splitlines():
            if "Operation not permitted" in line:
                continue
            if "Permission denied" in line:
                deferred.append(line.strip())
                continue
            raise SystemExit(f"ditto failed:\n{res.stderr}")
    m_count = sum(1 + len(d) + len(f) for _, d, f in os.walk(mount))
    if m_count < 100:
        raise SystemExit(f"incomplete Data copy: only {m_count} entries copied")
    return deferred


def link_template_directories(mount: Path) -> None:
    for relative in READONLY:
        path = mount / relative
        if not path.is_dir() or path.is_symlink():
            continue
        subprocess.run(["chflags", "-R", "nouchg", str(path)], check=False)
        shutil.rmtree(path)
        os.symlink("/" + TEMPLATE + "/" + relative, path)


def link_template_files(mount: Path) -> tuple[int, int]:
    kept = linked = 0
    for current, _, files in os.walk(mount):
        for name in files:
            path = Path(current) / name
            relative = path.relative_to(mount).as_posix()
            st = os.lstat(path)
            if not stat.S_ISREG(st.st_mode) or relative.startswith(KEEP):
                kept += int(stat.S_ISREG(st.st_mode))
                continue
            if st.st_flags:
                try:
                    os.chflags(path, 0)
                except OSError:
                    pass
            path.unlink()
            os.symlink("/" + TEMPLATE + "/" + relative, path)
            linked += 1
    return kept, linked


def write_file_mode(path: Path, data: bytes, mode: int) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    path.chmod(mode)


def add_user_staged(mount: Path, dslocal: Path, name: str, password: str, uid: int = 501, real_name: str | None = None) -> None:
    salt, iterations = os.urandom(32), 50000
    entropy = hashlib.pbkdf2_hmac("sha512", password.encode(), salt, iterations, 128)
    shadow = plistlib.dumps(
        {"SALTED-SHA512-PBKDF2": {"entropy": entropy, "iterations": iterations, "salt": salt}},
        fmt=plistlib.FMT_BINARY,
    )
    guid = str(uuid.uuid4()).upper()
    user_plist = plistlib.dumps({
        "name": [name],
        "realname": [real_name or name],
        "uid": [str(uid)],
        "gid": ["20"],
        "home": [f"/Users/{name}"],
        "shell": ["/bin/zsh"],
        "generateduid": [guid],
        "passwd": ["********"],
        "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"],
        "ShadowHashData": [shadow],
        "_writers_passwd": [name],
        "_writers_realname": [name],
        "_writers_hint": [name],
    }, fmt=plistlib.FMT_BINARY)
    # Stage for mount-phase-1 apfs_boot_util_tb321fu (UID 0 root), because APFS Role:System
    # volumes enforce 0700 root:wheel on dslocal/nodes/Default against unprivileged host users.
    stage_dir = mount / "private/var/db/.unixnu_seed_dslocal"
    write_file_mode(stage_dir / f"{name}.plist", user_plist, 0o600)
    write_file_mode(stage_dir / "account.txt", f"{name}\n{guid}\n".encode(), 0o600)
    # Also populate directly if dslocal/groups happened to be copied readable
    if (dslocal / "groups/admin.plist").is_file():
        write_file_mode(dslocal / "users" / f"{name}.plist", user_plist, 0o600)
        for group in ("admin", "staff"):
            gpath = dslocal / "groups" / f"{group}.plist"
            record = plistlib.loads(gpath.read_bytes())
            record["users"] = [u for u in record.get("users", []) if u != name] + [name]
            record["groupmembers"] = [g for g in record.get("groupmembers", []) if g != guid] + [guid]
            write_file_mode(gpath, plistlib.dumps(record, fmt=plistlib.FMT_BINARY), 0o600)


def add_home_and_ca_prefs(template: Path, mount: Path, name: str) -> None:
    home = mount / "Users" / name
    home.mkdir(parents=True, exist_ok=True)
    for part in ("Non_localized", "English.lproj"):
        src = template / USER_TEMPLATE / part
        if src.is_dir():
            subprocess.run(["ditto", "--noqtn", str(src), str(home)], check=True)
    (home / ".skipbuddy").write_bytes(b"\n")
    home.chmod(0o750)
    for priv in ("Desktop", "Documents", "Downloads", "Library", "Movies", "Music", "Pictures"):
        if (home / priv).is_dir():
            (home / priv).chmod(0o700)
    perms = template / USER_TEMPLATE / "__permissions.plist"
    if perms.is_file():
        for entry in plistlib.loads(perms.read_bytes()):
            if entry.get("Command") == "CHMOD":
                for rel in entry.get("Paths", []):
                    target = home / rel.lstrip("/")
                    if target.exists():
                        target.chmod(int(entry["Argument"], 8))
    # Set uncompressed BGRA8 CoreAnimation preferences for both user `unixnu` and `root` (WindowServer).
    ca_prefs = {
        "CAEnableDeepFramebuffer": False,
        "CAEnableFramebufferCompression": False,
        "CAEnableIOSurfaceCompression": False,
    }
    for pref_dir in (home / "Library/Preferences", mount / "private/var/root/Library/Preferences", mount / "Library/Preferences"):
        pref_dir.mkdir(parents=True, exist_ok=True)
        gp = pref_dir / ".GlobalPreferences.plist"
        cur = plistlib.loads(gp.read_bytes()) if gp.is_file() else {}
        cur.update(ca_prefs)
        write_file_mode(gp, plistlib.dumps(cur, fmt=plistlib.FMT_BINARY), 0o644)
    # Keep Apple's legacy black Accessibility Keyboard disabled by default; Wave 2 uses
    # tb321fu-liquidkbd (Liquid Glass Pinyin OSK).
    ua_path = home / "Library/Preferences/com.apple.universalaccess.plist"
    ua = plistlib.loads(ua_path.read_bytes()) if ua_path.is_file() else {}
    ua.update({
        "virtualKeyboardOnOff": False,
        "AssistiveControlType": 0,
        "virtualKeyboardEnabledByAccessibility": False,
    })
    write_file_mode(ua_path, plistlib.dumps(ua, fmt=plistlib.FMT_BINARY), 0o644)
    # Also create /Users/Shared/tb321fu-diag directory for live diagd snapshots.
    (mount / "Users/Shared/tb321fu-diag").mkdir(parents=True, exist_ok=True)


def kcpassword_bytes(password: str) -> bytes:
    data = password.encode() + b"\0"
    data += bytes(-len(data) % 12)
    return bytes(b ^ KCPASSWORD_KEY[i % len(KCPASSWORD_KEY)] for i, b in enumerate(data))


def add_auto_login(mount: Path, name: str, password: str) -> None:
    path = mount / LOGINWINDOW_PREFS
    prefs = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    prefs["autoLoginUser"] = name
    prefs["accessibilitySettings"] = {
        "virtualKeyboardOnOff": False,
        "AssistiveControlType": 0,
    }
    write_file_mode(path, plistlib.dumps(prefs, fmt=plistlib.FMT_BINARY), 0o644)
    write_file_mode(mount / KCPASSWORD, kcpassword_bytes(password), 0o600)


def remove_volume_logs(mount: Path) -> None:
    for name in (".fseventsd", ".Spotlight-V100"):
        path = mount / name
        if name == ".fseventsd" and path.is_dir():
            (path / "no_log").touch()
        for _ in range(10):
            shutil.rmtree(path, ignore_errors=True)
            if not path.exists():
                break
            subprocess.run(["sleep", "0.5"])


def fletcher64(data: bytes) -> bytes:
    lo = hi = 0
    for (word,) in struct.iter_unpack("<I", data):
        lo = (lo + word) % 0xFFFFFFFF
        hi = (hi + lo) % 0xFFFFFFFF
    c0 = 0xFFFFFFFF - ((lo + hi) % 0xFFFFFFFF)
    c1 = 0xFFFFFFFF - ((lo + c0) % 0xFFFFFFFF)
    return struct.pack("<II", c0, c1)


def set_volume_uuid(raw: Path, new_uuid: uuid.UUID) -> None:
    data = bytearray(raw.read_bytes())
    if data[32:36] != b"NXSB":
        raise SystemExit(f"{raw}: missing NXSB APFS container superblock")
    bsize = struct.unpack_from("<I", data, 36)[0]
    found = set()
    patched = 0
    for block in range(0, len(data) - bsize + 1, bsize):
        if data[block + 32:block + 36] != b"APSB":
            continue
        if fletcher64(data[block + 8:block + bsize]) != data[block:block + 8]:
            continue
        found.add(bytes(data[block + 240:block + 256]))
        data[block + 240:block + 256] = new_uuid.bytes
        data[block:block + 8] = fletcher64(data[block + 8:block + bsize])
        patched += 1
    if len(found) != 1 or patched == 0:
        raise SystemExit(f"{raw}: expected 1 APFS volume UUID, found {len(found)} (patched={patched})")
    raw.write_bytes(data)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("os_dmg", type=Path, help="Decrypted IPSW OS disk image (141-22233-021.dmg)")
    parser.add_argument("output", type=Path, help="Output packed DBRDISK1 Data seed (.dbr)")
    parser.add_argument("--gib", type=int, default=13, help="Target logical Data size in GiB (default: 13)")
    parser.add_argument("--user", default="unixnu", help="Admin username (default: unixnu)")
    parser.add_argument("--password", default="unixnu", help="Admin password (default: unixnu)")
    parser.add_argument("--volume-uuid", type=uuid.UUID, default=DEFAULT_UUID)
    parser.add_argument("--force", action="store_true", help="Overwrite output if it exists")
    args = parser.parse_args()

    if not args.os_dmg.is_file():
        raise SystemExit(f"OS image not found: {args.os_dmg}")
    if args.output.exists() and not args.force:
        raise SystemExit(f"Output exists (pass --force to overwrite): {args.output}")
    if not 3 <= args.gib <= 132:
        raise SystemExit(f"TB321FU sda17 requires --gib in 3..132 (13 for 32 GiB, 130 for 150 GiB), got {args.gib}")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with os_mount_nosudo(args.os_dmg) as os_root:
        template = os_root / TEMPLATE
        if not (os_root / "sbin/launchd").is_file() or not template.is_dir():
            raise SystemExit(f"{args.os_dmg}: not a valid macOS system volume")
        with tempfile.TemporaryDirectory(prefix="tb321fu-data-seed-", dir=args.output.parent) as td:
            work = Path(td)
            scratch_cdr = work / "scratch.cdr"
            seed_cdr = work / "seed.cdr"
            with new_volume_nosudo(scratch_cdr, "2g") as scratch:
                deferred = copy_template_nosudo(template, scratch)
                done = scratch / "private/var/db/.AppleSetupDone"
                write_file_mode(done, b"", 0o644)
                add_user_staged(scratch, scratch / DSLOCAL, args.user, args.password, uid=501, real_name="TB321FU Admin")
                link_template_directories(scratch)
                kept, linked = link_template_files(scratch)
                write_file_mode(
                    scratch / SETUP_SKIP,
                    plistlib.dumps({"SkipSetupItems": SETUP_SKIP_ITEMS}, fmt=plistlib.FMT_XML),
                    0o644,
                )
                add_home_and_ca_prefs(template, scratch, args.user)
                write_file_mode(
                    scratch / KEYBOARD_TYPE,
                    plistlib.dumps({"keyboardtype": {"0-0-0": 40}}, fmt=plistlib.FMT_XML),
                    0o644,
                )
                add_auto_login(scratch, args.user, args.password)
                remove_volume_logs(scratch)
                with new_volume_nosudo(seed_cdr, "512m") as seed_mnt:
                    subprocess.run(["ditto", "--noqtn", str(scratch), str(seed_mnt)], check=True)
                    remove_volume_logs(seed_mnt)
            scratch_cdr.unlink(missing_ok=True)
            set_volume_uuid(seed_cdr, args.volume_uuid)
            base_dbr = work / "base.dbr"
            packed_ramdisk.pack(seed_cdr, base_dbr)
            grown_dbr = work / "data.dbr"
            subprocess.run([
                sys.executable,
                str(UNIXNU_CORE / "scripts/seed-data-grow.py"),
                "--gib", str(args.gib),
                str(base_dbr), str(grown_dbr),
            ], check=True)
            grown_dbr.replace(args.output)

    sha = hashlib.sha256(args.output.read_bytes()).hexdigest()
    meta = {
        "output": str(args.output),
        "bytes": args.output.stat().st_size,
        "sha256": sha,
        "logical_gib": args.gib,
        "volume_uuid": str(args.volume_uuid).upper(),
        "user": args.user,
        "auto_login": True,
        "skip_setup": True,
        "kept_files": kept,
        "linked_files": linked,
        "deferred_root_only_entries": len(deferred),
        "nosudo_two_stage_owners": True,
    }
    args.output.with_suffix(".json").write_text(json.dumps(meta, indent=2) + "\n")
    print(json.dumps(meta, indent=2))


if __name__ == "__main__":
    main()
