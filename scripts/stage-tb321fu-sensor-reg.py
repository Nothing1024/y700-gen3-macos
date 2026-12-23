#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage TB321FU (Lenovo Legion Y700 Gen 3 / kirby) sensor JSON configs locally.

Reads stock vendor sensor configs from ../vendor_blobs/vendor_extracted/etc/sensors/
and generates an untracked C header inside .cache/tb321fu-sensor-reg/Tb321fuSensorsRegistryData.h
for Tb321fuFastRpc.cpp (in-kernel sscrpcd for ADSP sensorspd).

No proprietary vendor JSONs are committed to git; when vendor_blobs is absent
(e.g. clean open-source checkout without device dumps), an empty fallback header
is generated so kernel builds still succeed cleanly.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import sys

DEVICE = Path(__file__).resolve().parents[1]
DEFAULT_VENDOR_DIR = DEVICE.parent / "vendor_blobs/vendor_extracted/etc/sensors"
DEFAULT_OUT = DEVICE / ".cache/tb321fu-sensor-reg/Tb321fuSensorsRegistryData.h"

# Curated TB321FU (kirby / SM8650P / soc_id=577 / hw_platform=QRD / sensor_tp=Kirby)
# sensor config JSONs matching drivers compiled into stock TB321FU adsp.mbn:
#   - Sensortek stk3a5x Ambient Light Sensor (I2C bus 2 @ 0x46, chip pin 64)
#   - ST lsm6dso & TDK icm4x6xx 6-axis IMU (Kirby board variants)
#   - MEMSIC mmc56x3x & QST qmc630x 3-axis Magnetometer
#   - ROHM bu52053nvx Hall sensor (Kirby chip pin 65)
#   - SM8650 Lanai default sensors, IRQ, power, and core SEE framework settings
CURATED_JSONS = [
    "lahai_stk3a5x_0.json",
    "lanai_lsm6dso_kirby.json",
    "lanai_icm4x6xx_0_kirby.json",
    "lahai_mmc56x3x_0.json",
    "lahai_qmc630x_0.json",
    "lanai_bu52053nvx_0_kirby.json",
    "lanai_default_sensors.json",
    "lanai_irq.json",
    "lanai_power_0.json",
    "sns_cm.json",
    "sns_dae.json",
    "sns_diag_filter.json",
    "sns_gyro_cal.json",
    "sns_mag_cal.json",
]

# Stock TB321FU sns_reg_config with Kirby sensor_tp mapping (verified in adsp.mbn & iPadOS 17 Kirby IMU).
SNS_REG_CONFIG = (
    "version=1\n"
    "file=hw_platform=/sys/devices/soc0/hw_platform\n"
    "file=platform_subtype=/sys/devices/soc0/platform_subtype\n"
    "file=platform_subtype_id=/sys/devices/soc0/platform_subtype_id\n"
    "file=platform_version=/sys/devices/soc0/platform_version\n"
    "file=soc_id=/sys/devices/soc0/soc_id\n"
    "file=sensor_tp=/sys/devices/soc0/sensor_tp\n"
    "file=input=json.lst\n"
    "file=revision=/sys/devices/soc0/revision\n"
    "file=output=/mnt/vendor/persist/sensors/registry/registry\n"
    "property=persist.vendor.sensors.enable.property=/mnt/vendor/persist/sensors/registry/file1\n"
    "property=persist.vendor.sensors.enable.property1=/mnt/vendor/persist/sensors/registry/file2\n"
).encode("ascii")

DEFAULT_MTIME = 1785921179


def emit_header(entries: list[tuple[str, bytes, int]], out_path: Path) -> None:
    entries = sorted(entries, key=lambda item: item[0])
    blob = bytearray()
    meta: list[tuple[str, int, int, int]] = []
    for name, data, mtime in entries:
        off = len(blob)
        blob.extend(data)
        blob.append(0)  # NUL terminator for safe C string consumers
        meta.append((name, off, len(data), mtime))

    lines: list[str] = [
        "// SPDX-License-Identifier: BSD-2-Clause-Patent",
        "// Auto-generated locally by scripts/stage-tb321fu-sensor-reg.py (untracked cache).",
        "#pragma once",
        "#include <stdint.h>",
        "",
        "struct Tb321fuSensorRegEntry {",
        "    const char *name;",
        "    uint32_t offset;",
        "    uint32_t size;",
        "    int64_t mtime;",
        "};",
        "",
    ]

    if blob:
        lines.append("#ifdef __APPLE__")
        lines.append('static uint8_t kTb321fuSensorRegBlob[] __attribute__((section("__DATA,__data"))) = {')
        lines.append("#else")
        lines.append("static const uint8_t kTb321fuSensorRegBlob[] = {")
        lines.append("#endif")
        for i in range(0, len(blob), 20):
            chunk = ", ".join(str(b) for b in blob[i:i + 20])
            lines.append(f"    {chunk},")
        lines.append("};")
    else:
        lines.append("static const uint8_t kTb321fuSensorRegBlob[1] = { 0 };")
    lines.append("")

    if meta:
        lines.append("static const Tb321fuSensorRegEntry kTb321fuSensorConfigEntries[] = {")
        for name, off, sz, mt in meta:
            esc = name.replace("\\", "\\\\").replace('"', '\\"')
            lines.append(f'    {{ "{esc}", {off}u, {sz}u, {mt}LL }},')
        lines.append("};")
        lines.append(
            f"static constexpr uint32_t kTb321fuSensorConfigCount = {len(meta)}u;"
        )
    else:
        lines.append("static const Tb321fuSensorRegEntry kTb321fuSensorConfigEntries[1] = {{ \"\", 0u, 0u, 0LL }};")
        lines.append("static constexpr uint32_t kTb321fuSensorConfigCount = 0u;")
    lines.append("")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines), encoding="utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--vendor-dir", type=Path, default=DEFAULT_VENDOR_DIR)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--require-vendor", action="store_true",
                    help="Fail if vendor_blobs sensor JSONs are missing")
    args = ap.parse_args()

    cfg_dir = args.vendor_dir / "config"
    entries: list[tuple[str, bytes, int]] = []
    included_jsons: list[str] = []

    if cfg_dir.is_dir():
        for name in CURATED_JSONS:
            path = cfg_dir / name
            if path.is_file():
                entries.append((name, path.read_bytes(), DEFAULT_MTIME))
                included_jsons.append(name)
        if not included_jsons:
            if args.require_vendor:
                raise SystemExit(f"No curated TB321FU sensor JSONs found under {cfg_dir}")
        else:
            json_lst = ("\n".join(included_jsons) + "\n").encode("ascii")
            entries.append(("json.lst", json_lst, DEFAULT_MTIME))
            entries.append(("sns_reg_config", SNS_REG_CONFIG, DEFAULT_MTIME))
    elif args.require_vendor:
        raise SystemExit(f"Vendor sensor directory missing: {cfg_dir}")

    emit_header(entries, args.out)
    total_bytes = sum(len(d) for _, d, _ in entries)
    print(f"[OK] Staged {len(included_jsons)} TB321FU sensor JSONs ({total_bytes} B total) -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
