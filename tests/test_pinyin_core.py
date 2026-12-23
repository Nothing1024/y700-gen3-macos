# SPDX-License-Identifier: BSD-2-Clause-Patent
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OSK_DIR = ROOT / "tools/tb321fu-osk"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "Tb321fuPinyinCore.h"

using namespace tb321fupinyin;

static bool contains(const std::vector<std::string> &v, const std::string &s) {
    for (const auto &x : v) if (x == s) return true;
    return false;
}

int main() {
    PinyinEngine eng;

    // Exact everyday phrases
    auto c1 = eng.query("nihao");
    assert(!c1.empty() && c1[0] == "你好");
    auto c2 = eng.query("pingban");
    assert(!c2.empty() && c2[0] == "平板");
    auto c3 = eng.query("zhengjiuzhe");
    assert(!c3.empty() && c3[0] == "拯救者");

    // Multi-syllable DP composition ("woai" -> "我爱")
    auto segs = eng.segment("woaini");
    assert(segs.size() == 3 && segs[0] == "wo" && segs[1] == "ai" && segs[2] == "ni");
    auto c4 = eng.query("woaini");
    assert(contains(c4, "我爱你"));

    // Apostrophe separation ("xi'an")
    auto segs2 = eng.segment("xi'an");
    assert(segs2.size() == 2 && segs2[0] == "xi" && segs2[1] == "an");

    // Prefix matching for partial typing + Latin fallback
    auto c5 = eng.query("zh");
    assert(c5.size() >= 2 && contains(c5, "zh"));

    // User commit frequency learning bumps chosen candidate to #1
    auto before = eng.query("shi");
    assert(contains(before, "时"));
    eng.recordCommit("shi", "时");
    auto after = eng.query("shi");
    assert(!after.empty() && after[0] == "时");

    // Case normalization & non-ASCII/digit robustness
    auto c6 = eng.query("NiHao123!");
    assert(!c6.empty() && c6[0] == "你好");

    printf("PASS: all Tb321fuPinyinCore tests passed under ASan+UBSan\n");
    return 0;
}
"""


class PinyinCoreTests(unittest.TestCase):
    def test_pinyin_core_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tb321fu-pinyin-test-") as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            subprocess.run(
                [
                    "clang++",
                    "-std=c++17",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer",
                    "-I",
                    str(OSK_DIR),
                    str(src),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS: all Tb321fuPinyinCore tests passed", res.stdout)


if __name__ == "__main__":
    unittest.main()
