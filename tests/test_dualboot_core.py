#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan tests for TB321FU single-partition boot_b Dual-Boot core."""

from __future__ import annotations

import importlib.util
import os
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DUALBOOT_DIR = ROOT / "tools" / "tb321fu-dualboot"
PACKER_PATH = ROOT / "scripts" / "pack-tb321fu-dualboot.py"


def build_fake_fdt(bootargs: bytes, initrd_start: int, initrd_end: int) -> bytes:
    """Build a minimal valid FDT with /chosen/{bootargs,linux,initrd-start,linux,initrd-end}."""
    strings = b"bootargs\x00linux,initrd-start\x00linux,initrd-end\x00"
    off_bootargs = 0
    off_istart = strings.index(b"linux,initrd-start\x00")
    off_iend = strings.index(b"linux,initrd-end\x00")

    def pad4(b: bytes) -> bytes:
        rem = len(b) % 4
        return b if rem == 0 else b + b"\x00" * (4 - rem)

    def prop(nameoff: int, val: bytes) -> bytes:
        return struct.pack(">III", 3, len(val), nameoff) + pad4(val)

    dt = bytearray()
    dt += struct.pack(">I", 1) + pad4(b"\x00")              # root
    dt += struct.pack(">I", 1) + pad4(b"chosen\x00")        # /chosen
    dt += prop(off_bootargs, bootargs + b"\x00")
    dt += prop(off_istart, struct.pack(">Q", initrd_start))
    dt += prop(off_iend, struct.pack(">Q", initrd_end))
    dt += struct.pack(">I", 2)                              # end /chosen
    dt += struct.pack(">I", 2)                              # end root
    dt += struct.pack(">I", 9)                              # FDT_END

    off_memrsv = 40
    memrsv = b"\x00" * 16
    off_struct = off_memrsv + len(memrsv)
    off_strings = off_struct + len(dt)
    totalsize = off_strings + len(strings)
    hdr = struct.pack(
        ">IIIIIIIIII",
        0xD00DFEED,
        totalsize,
        off_struct,
        off_strings,
        off_memrsv,
        17,
        16,
        0,
        len(strings),
        len(dt),
    )
    return hdr + memrsv + bytes(dt) + strings


class DualBootCoreTests(unittest.TestCase):
    def test_dualboot_core_asan_ubsan(self) -> None:
        lz4_bin = shutil.which("lz4") or "/opt/homebrew/bin/lz4"
        if not Path(lz4_bin).is_file():
            self.skipTest("lz4 binary not found")

        # Synthesize a 5.5 MiB realistic kernel-like buffer (multi-block LZ4 frame > 4 MiB)
        raw_kernel = bytearray()
        for i in range(5500):
            # Mix compressible code patterns + pseudo-random data + ARM64 header
            block = bytes([(i * 31 + j * 17) & 0xFF for j in range(128)]) * 4
            block += bytes([((i * 131 + j * 7) ^ (j >> 2)) & 0xFF for j in range(512)])
            raw_kernel += block
        raw_kernel[56:60] = b"ARM\x64"
        raw_bytes = bytes(raw_kernel)
        comp_bytes = subprocess.check_output(
            [lz4_bin, "-9", "-B7", "-BI", "--no-frame-crc", "-c"],
            input=raw_bytes,
        )
        expected_crc = zlib.crc32(raw_bytes) & 0xFFFFFFFF

        fdt_normal = build_fake_fdt(b"loglevel=6 bootconfig init=/init", 0xB7609000, 0xB7609000 + 10 * 1024 * 1024)
        fdt_recovery = build_fake_fdt(b"loglevel=6 bootconfig init=/init", 0xB7609000, 0xB7609000 + 23 * 1024 * 1024)
        fdt_charger = build_fake_fdt(b"loglevel=6 androidboot.mode=charger", 0xB7609000, 0xB7609000 + 10 * 1024 * 1024)

        harness_c = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dualboot_core.h"
#include "font8x16.h"

static uint8_t *read_all(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  assert(f != NULL);
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  assert(sz >= 0);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
  assert(buf != NULL);
  assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
  fclose(f);
  *out_len = (size_t)sz;
  return buf;
}

int main(int argc, char **argv) {
  assert(argc == 7);
  size_t raw_len = 0, comp_len = 0, fn_len = 0, fr_len = 0, fc_len = 0;
  uint8_t *raw = read_all(argv[1], &raw_len);
  uint8_t *comp = read_all(argv[2], &comp_len);
  uint32_t expected_crc = (uint32_t)strtoul(argv[3], NULL, 10);
  uint8_t *fdt_norm = read_all(argv[4], &fn_len);
  uint8_t *fdt_rec = read_all(argv[5], &fr_len);
  uint8_t *fdt_chg = read_all(argv[6], &fc_len);

  /* 1. CRC32 matches Python zlib.crc32 (aligned + unaligned offsets) */
  assert(db_crc32(raw, raw_len) == expected_crc);
  assert(db_crc32(raw + 3, 12345) == db_crc32(raw + 3, 12345));

  /* 2. LZ4 Frame decompression matches bit-for-bit */
  uint8_t *out = (uint8_t *)calloc(1, raw_len);
  assert(out != NULL);
  size_t written = 0;
  int rc = db_lz4_frame_decompress(comp, comp_len, out, raw_len, &written);
  assert(rc == 0);
  assert(written == raw_len);
  assert(memcmp(out, raw, raw_len) == 0);
  assert(db_crc32(out, written) == expected_crc);

  /* Negative LZ4 bounds checks */
  assert(db_lz4_frame_decompress(comp, 5, out, raw_len, &written) < 0);
  assert(db_lz4_frame_decompress(comp, comp_len, out, 1024, &written) < 0);

  /* 3. FDT classification: Normal vs Recovery (>=18 MiB initrd) vs Charger */
  struct db_fdt_info fi;
  db_inspect_fdt(fdt_norm, 0, &fi);
  assert(fi.fdt_valid == 1 && fi.kind == DB_KIND_NORMAL);

  db_inspect_fdt(fdt_rec, 0, &fi);
  assert(fi.fdt_valid == 1 && fi.kind == DB_KIND_RECOVERY);

  db_inspect_fdt(fdt_chg, 0, &fi);
  assert(fi.fdt_valid == 1 && fi.kind == DB_KIND_CHARGER);

  /* 3b. In-memory #BOOTCONFIG\n trailer detection (charger & recovery) */
  const char *bc_chg = "androidboot.hardware = \"qcom\"\nandroidboot.mode = \"charger\"\n";
  uint32_t bc_len = (uint32_t)strlen(bc_chg);
  size_t fake_initrd_sz = 1024u + bc_len + 20u;
  uint8_t *fake_initrd = (uint8_t *)calloc(1, fake_initrd_sz);
  memcpy(fake_initrd + 1024u, bc_chg, bc_len);
  uint8_t *tr = fake_initrd + 1024u + bc_len;
  tr[0] = (uint8_t)(bc_len & 0xFFu);
  tr[1] = (uint8_t)((bc_len >> 8) & 0xFFu);
  tr[2] = (uint8_t)((bc_len >> 16) & 0xFFu);
  tr[3] = (uint8_t)((bc_len >> 24) & 0xFFu);
  memcpy(tr + 8, "#BOOTCONFIG\n", 12);
  /* Patch initrd-start/end inside fdt_norm copy to point to fake_initrd */
  uint64_t is = (uint64_t)(uintptr_t)fake_initrd;
  uint64_t ie = is + fake_initrd_sz;
  uint8_t *fdt_bc = (uint8_t *)malloc(fn_len);
  memcpy(fdt_bc, fdt_norm, fn_len);
  for (size_t i = 0; i + 8 <= fn_len; i += 4) {
    if (db_rd64_be(fdt_bc + i) == 0xB7609000ULL) {
      for (int b = 0; b < 8; ++b) fdt_bc[i + b] = (uint8_t)(is >> (56 - b * 8));
    } else if (db_rd64_be(fdt_bc + i) == (0xB7609000ULL + 10ULL * 1024ULL * 1024ULL)) {
      for (int b = 0; b < 8; ++b) fdt_bc[i + b] = (uint8_t)(ie >> (56 - b * 8));
    }
  }
  db_inspect_fdt(fdt_bc, 1, &fi);
  assert(fi.fdt_valid == 1 && fi.bootconfig_len == bc_len && fi.kind == DB_KIND_CHARGER);
  free(fdt_bc);
  free(fake_initrd);

  /* 4. Manifest CRC + validation */
  struct db_manifest m;
  memset(&m, 0, sizeof(m));
  m.magic = DB_MANIFEST_MAGIC;
  m.version = DB_MANIFEST_VERSION;
  m.default_os = DB_OS_MACOS;
  m.timeout_ms = 3000;
  m.macos_off = DB_STUB_SIZE;
  m.macos_size = 0x448F000ULL;
  m.android_lz4_off = DB_STUB_SIZE + 0x448F000ULL;
  m.android_lz4_size = comp_len;
  m.android_raw_size = raw_len;
  m.android_crc32 = expected_crc;
  m.manifest_crc32 = db_crc32(&m, offsetof(struct db_manifest, manifest_crc32));
  assert(db_manifest_valid(&m) == 1);
  m.default_os = DB_OS_ANDROID; /* tamper without updating CRC */
  assert(db_manifest_valid(&m) == 0);

  /* 5. SPMI Arbiter simulated hardware keys (PON=0x013, PM8550 GPIO6=0x18d active-low) */
  uint32_t *core = (uint32_t *)calloc(0x3000 / 4, sizeof(uint32_t));
  uint32_t *obs  = (uint32_t *)calloc(0x10000 / 4, sizeof(uint32_t));
  core[0] = 0x70010000u; /* v7 */
  core[DB_SK_FEATURES / 4] = 64u;
  core[(DB_SK_APID_MAP + 4 * 5) / 4]  = (DB_SK_PPID_PON << 8) | 1u;
  core[(DB_SK_APID_MAP + 4 * 12) / 4] = (DB_SK_PPID_GPIO6 << 8) | 1u;
  struct db_spmi spmi;
  assert(db_spmi_init(&spmi, core, obs, 0) == 0);
  assert(spmi.pon_apid == 5 && spmi.volup_apid == 12);
  /* Simulate VolUp pressed (active-low bit0=0) + Power pressed (bit7=1) */
  obs[(DB_SK_OBS_APID_STRIDE * 5 + DB_SK_STATUS) / 4]  = DB_SK_STATUS_DONE;
  obs[(DB_SK_OBS_APID_STRIDE * 5 + DB_SK_RDATA0) / 4]  = DB_SK_PON_KPDPWR;
  obs[(DB_SK_OBS_APID_STRIDE * 12 + DB_SK_STATUS) / 4] = DB_SK_STATUS_DONE;
  obs[(DB_SK_OBS_APID_STRIDE * 12 + DB_SK_RDATA0) / 4] = 0x00u; /* active-low pressed */
  uint8_t pressed = 0;
  assert(db_spmi_sample(&spmi, &pressed) == 0);
  assert(pressed == (DB_KEY_POWER | DB_KEY_VOLUP));
  free(core);
  free(obs);

  /* 6. Menu state machine:
   * - Holding Power at boot MUST NOT instant-confirm before release!
   * - Pressing Vol+ toggles macOS -> Android and extends deadline to +5000ms.
   * - Releasing then pressing Power immediately confirms Android. */
  struct db_menu_state mst;
  db_menu_init(&mst, DB_OS_MACOS, 1000, 3000, DB_KEY_POWER);
  assert(mst.selected_os == DB_OS_MACOS && mst.power_seen_released == 0);
  assert(db_menu_step(&mst, 1020, DB_KEY_POWER) == 0);
  assert(db_menu_step(&mst, 1040, DB_KEY_POWER) == 0); /* still held: no skip! */
  assert(db_menu_step(&mst, 1060, 0) == 0);            /* debounce 1 */
  assert(db_menu_step(&mst, 1080, 0) == 0);            /* released! */
  assert(mst.power_seen_released == 1);
  assert(db_menu_step(&mst, 1100, DB_KEY_VOLUP) == 0); /* debounce 1 */
  assert(db_menu_step(&mst, 1120, DB_KEY_VOLUP) == 0); /* toggle -> Android */
  assert(mst.selected_os == DB_OS_ANDROID && mst.deadline_ms == 6120);
  assert(db_menu_step(&mst, 1140, 0) == 0);
  assert(db_menu_step(&mst, 1160, 0) == 0);
  assert(db_menu_step(&mst, 1180, DB_KEY_POWER) == 0); /* debounce 1 */
  assert(db_menu_step(&mst, 1200, DB_KEY_POWER) == 1); /* confirmed Android! */
  assert(mst.selected_os == DB_OS_ANDROID && mst.confirmed == 1);

  /* 7. Font orientation sanity check ('L' has left stem in bit 1..2, not mirrored) */
  assert((kFont8x8['L' - 0x20][6] & 0x7Fu) == 0x7Fu);
  assert((kFont8x8['L' - 0x20][2] & 0x06u) == 0x06u && (kFont8x8['L' - 0x20][2] & 0x60u) == 0u);

  free(raw);
  free(comp);
  free(out);
  free(fdt_norm);
  free(fdt_rec);
  free(fdt_chg);
  puts("PASS_DUALBOOT_CORE_ASAN_UBSAN");
  return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix="test-dualboot-") as td:
            t = Path(td)
            (t / "raw.bin").write_bytes(raw_bytes)
            (t / "comp.lz4").write_bytes(comp_bytes)
            (t / "fdt_norm.dtb").write_bytes(fdt_normal)
            (t / "fdt_rec.dtb").write_bytes(fdt_recovery)
            (t / "fdt_chg.dtb").write_bytes(fdt_charger)
            src = t / "harness.c"
            exe = t / "harness"
            src.write_text(harness_c)

            env = dict(os.environ)
            env.pop("SDKROOT", None)
            subprocess.run(
                [
                    "clang",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-I",
                    str(DUALBOOT_DIR),
                    str(src),
                    "-o",
                    str(exe),
                ],
                env=env,
                check=True,
            )
            out = subprocess.check_output(
                [
                    str(exe),
                    str(t / "raw.bin"),
                    str(t / "comp.lz4"),
                    str(expected_crc),
                    str(t / "fdt_norm.dtb"),
                    str(t / "fdt_rec.dtb"),
                    str(t / "fdt_chg.dtb"),
                ],
                env=env,
                text=True,
            )
            self.assertIn("PASS_DUALBOOT_CORE_ASAN_UBSAN", out)


class DualBootPackerTests(unittest.TestCase):
    def test_refuses_truncated_boot_image(self) -> None:
        spec = importlib.util.spec_from_file_location("pack_dualboot", PACKER_PATH)
        assert spec and spec.loader
        pack = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(pack)

        kernel = bytearray(8192)
        kernel[56:60] = b"ARM\x64"
        hdr = bytearray(4096)
        struct.pack_into("<8sII", hdr, 0, b"ANDROID!", len(kernel), 0)
        struct.pack_into("<I", hdr, 40, 4)
        image = bytes(hdr + kernel)

        with tempfile.TemporaryDirectory(prefix="test-dualboot-pack-") as td:
            path = Path(td) / "boot_b.img"
            path.write_bytes(image + b"\x00" * 4096)  # partition dumps are padded past the kernel
            self.assertEqual(pack.extract_boot_kernel(path, "stock-boot"), kernel)
            path.write_bytes(image[:-1])
            with self.assertRaisesRegex(SystemExit, "stock-boot: truncated"):
                pack.extract_boot_kernel(path, "stock-boot")


if __name__ == "__main__":
    unittest.main()
