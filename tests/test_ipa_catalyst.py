# SPDX-License-Identifier: BSD-2-Clause-Patent
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IPA_DIR = ROOT / "tools/tb321fu-ipa-catalyst"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "Tb321fuIpaCatalystCore.h"

static size_t build_synthetic_arm64_macho(uint8_t *buf, uint32_t platform, uint32_t cryptid) {
    struct mach_header_64 hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = MH_MAGIC_64;
    hdr.cputype = CPU_TYPE_ARM64;
    hdr.cpusubtype = CPU_SUBTYPE_ARM64_ALL;
    hdr.filetype = MH_EXECUTE;
    hdr.ncmds = 2;
    hdr.sizeofcmds = sizeof(struct encryption_info_command_64) + sizeof(struct build_version_command);

    struct encryption_info_command_64 enc;
    memset(&enc, 0, sizeof(enc));
    enc.cmd = LC_ENCRYPTION_INFO_64;
    enc.cmdsize = sizeof(enc);
    enc.cryptid = cryptid;

    struct build_version_command bv;
    memset(&bv, 0, sizeof(bv));
    bv.cmd = LC_BUILD_VERSION;
    bv.cmdsize = sizeof(bv);
    bv.platform = platform;
    bv.minos = 0x000c0000;  // 12.0.0 -> should be raised to 14.0.0
    bv.sdk = 0x00110000;    // 17.0.0 -> preserved

    size_t off = 0;
    memcpy(buf + off, &hdr, sizeof(hdr)); off += sizeof(hdr);
    memcpy(buf + off, &enc, sizeof(enc)); off += sizeof(enc);
    memcpy(buf + off, &bv, sizeof(bv)); off += sizeof(bv);
    return off;
}

int main() {
    uint8_t buf[512];
    TbIpaPatchReport rep;

    // 1. Decrypted ARM64 iOS Mach-O -> rewritten to Mac Catalyst (6), minos >= 14.0
    size_t len = build_synthetic_arm64_macho(buf, PLATFORM_IOS, 0);
    assert(tb_ipa_patch_macho_buffer(buf, len, &rep) == TB_IPA_OK);
    assert(rep.slices_seen == 1 && rep.slices_patched == 1 && rep.encrypted_slices == 0);
    assert(rep.orig_platform == PLATFORM_IOS && rep.new_platform == PLATFORM_MACCATALYST);
    struct build_version_command bv;
    memcpy(&bv, buf + sizeof(struct mach_header_64) + sizeof(struct encryption_info_command_64), sizeof(bv));
    assert(bv.platform == PLATFORM_MACCATALYST && bv.minos == 0x000e0000 && bv.sdk == 0x00110000);

    // 2. FairPlay encrypted Mach-O (cryptid == 1) -> HARD REFUSAL, buffer untouched!
    len = build_synthetic_arm64_macho(buf, PLATFORM_IOS, 1);
    assert(tb_ipa_patch_macho_buffer(buf, len, &rep) == TB_IPA_ERR_ENCRYPTED_FAIRPLAY);
    assert(rep.encrypted_slices == 1 && rep.slices_patched == 0);
    memcpy(&bv, buf + sizeof(struct mach_header_64) + sizeof(struct encryption_info_command_64), sizeof(bv));
    assert(bv.platform == PLATFORM_IOS);

    // 3. Fat binary containing arm64 slice (big-endian FAT_CIGAM)
    uint8_t fat[1024];
    memset(fat, 0, sizeof(fat));
    struct fat_header fh = { FAT_CIGAM, OSSwapInt32(1) };
    struct fat_arch fa;
    memset(&fa, 0, sizeof(fa));
    fa.cputype = (cpu_type_t)OSSwapInt32(CPU_TYPE_ARM64);
    fa.offset = OSSwapInt32(256);
    size_t slen = build_synthetic_arm64_macho(fat + 256, PLATFORM_IOS, 0);
    fa.size = OSSwapInt32((uint32_t)slen);
    memcpy(fat, &fh, sizeof(fh));
    memcpy(fat + sizeof(fh), &fa, sizeof(fa));
    assert(tb_ipa_patch_macho_buffer(fat, 256 + slen, &rep) == TB_IPA_OK);
    assert(rep.slices_patched == 1 && rep.new_platform == PLATFORM_MACCATALYST);

    // 4. Truncated header rejected safely
    assert(tb_ipa_patch_macho_buffer(buf, 16, &rep) == TB_IPA_ERR_TRUNCATED);

    printf("PASS: all Tb321fuIpaCatalystCore tests passed under ASan+UBSan\n");
    return 0;
}
"""


class IpaCatalystCoreTests(unittest.TestCase):
    def test_macho_rewrite_and_fairplay_guard_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-ipa-test-") as td:
            src = Path(td) / "harness.c"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            subprocess.run(
                [
                    "clang",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-I",
                    str(IPA_DIR),
                    str(src),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS: all Tb321fuIpaCatalystCore tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
