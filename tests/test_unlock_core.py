# SPDX-License-Identifier: BSD-2-Clause-Patent
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UNLOCK_DIR = ROOT / "tools/tb321fu-unlock"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "Tb321fuUnlockCore.h"

int main() {
    // 1. Secret validation (PIN 4..8 digits, Pattern 4..9 unique 1..9)
    assert(tb_unlock_validate_secret(TB_UNLOCK_KIND_PIN, "1234"));
    assert(tb_unlock_validate_secret(TB_UNLOCK_KIND_PIN, "09876543"));
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PIN, "123"));
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PIN, "123456789"));
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PIN, "12a4"));

    assert(tb_unlock_validate_secret(TB_UNLOCK_KIND_PATTERN, "12369"));
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PATTERN, "123"));
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PATTERN, "1233"));  // duplicate node
    assert(!tb_unlock_validate_secret(TB_UNLOCK_KIND_PATTERN, "0123"));  // 0 invalid

    // 2. Seal + Verify round-trip (use 2000 iters in fast unit test, production defaults to 150k)
    uint8_t vault[1024];
    size_t vlen = 0;
    assert(tb_unlock_seal(TB_UNLOCK_KIND_PIN, "246810", "demo_user", "S3cret#Pass!", 2000,
                          vault, sizeof(vault), &vlen) == 0);
    assert(vlen > sizeof(TbUnlockVaultHeader));

    // Plaintext must NOT appear anywhere in vault blob.
    assert(memmem(vault, vlen, "demo_user", 9) == NULL);
    assert(memmem(vault, vlen, "S3cret#Pass!", 12) == NULL);

    char user[TB_UNLOCK_MAX_USER + 1] = {};
    char pass[TB_UNLOCK_MAX_PASS + 1] = {};
    uint64_t rem = 99;
    assert(tb_unlock_verify(vault, vlen, "246810", 1000, user, sizeof(user), pass, sizeof(pass), &rem) == 0);
    assert(strcmp(user, "demo_user") == 0);
    assert(strcmp(pass, "S3cret#Pass!") == 0);
    assert(rem == 0);

    // 3. Tampered ciphertext fails HMAC verification cleanly
    vault[sizeof(TbUnlockVaultHeader)] ^= 0x01;
    assert(tb_unlock_verify(vault, vlen, "246810", 1001, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    vault[sizeof(TbUnlockVaultHeader)] ^= 0x01;  // restore; fail_count is now 1

    // 4. Anti-bruteforce lockout schedule: 5 fails -> 60s, 8 -> 300s, 10 -> 900s
    for (int f = 2; f <= 4; ++f) {
        assert(tb_unlock_verify(vault, vlen, "000000", 1000 + (uint64_t)f, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
        assert(rem == 0);
    }
    // 5th wrong attempt triggers 60s lockout
    assert(tb_unlock_verify(vault, vlen, "000000", 1010, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 60);
    // Even correct PIN is rejected while locked out (1010 + 30 < 1070)
    assert(tb_unlock_verify(vault, vlen, "246810", 1040, user, sizeof(user), pass, sizeof(pass), &rem) == 2);
    assert(rem == 30);
    // After lockout expires (1071), wrong attempts climb to 8 -> 300s, then 10 -> 900s
    assert(tb_unlock_verify(vault, vlen, "000000", 1071, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 60);   // fail 6
    assert(tb_unlock_verify(vault, vlen, "000000", 1140, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 60);   // fail 7
    assert(tb_unlock_verify(vault, vlen, "000000", 1210, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 300);  // fail 8
    assert(tb_unlock_verify(vault, vlen, "000000", 1520, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 300);  // fail 9
    assert(tb_unlock_verify(vault, vlen, "000000", 1830, user, sizeof(user), pass, sizeof(pass), &rem) == 1);
    assert(rem == 900);  // fail 10

    // Backward wall-clock jump (RTC-less boot) clamps remaining lockout to <= 900s instead of locking for years.
    assert(tb_unlock_verify(vault, vlen, "000000", 100, user, sizeof(user), pass, sizeof(pass), &rem) == 2);
    assert(rem <= 900);

    // After 900s lockout expires from re-anchored nowSec=100 (100+900=1000), correct PIN succeeds and resets fail_count to 0.
    assert(tb_unlock_verify(vault, vlen, "246810", 1050, user, sizeof(user), pass, sizeof(pass), &rem) == 0);
    assert(rem == 0);
    TbUnlockVaultHeader hdr;
    memcpy(&hdr, vault, sizeof(hdr));
    assert(hdr.fail_count == 0 && hdr.lockout_until == 0);

    printf("PASS: all Tb321fuUnlockCore tests passed under ASan+UBSan\n");
    return 0;
}
"""


class UnlockCoreTests(unittest.TestCase):
    def test_unlock_vault_and_lockout_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-unlock-test-") as td:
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
                    str(UNLOCK_DIR),
                    str(src),
                    "-o",
                    str(exe),
                    "-framework",
                    "Security",
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS: all Tb321fuUnlockCore tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
