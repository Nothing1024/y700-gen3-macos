# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check both status localization branches without starting the app."""

from pathlib import Path
import subprocess
import tempfile
import unittest

STATUS = Path(__file__).resolve().parents[1] / "tools/tb321fu-status"


class StatusGpuTests(unittest.TestCase):
    def test_request_or_unavailable(self):
        harness = r"""
#import <AppKit/AppKit.h>
@interface TestLocale : NSObject @end
@implementation TestLocale
+ (NSArray *)preferredLanguages { return @[NSProcessInfo.processInfo.arguments.lastObject]; }
@end
#define NSLocale TestLocale
#define main status_app_main
#include "Tb321fuStatus.m"
#undef main

int main(void) {
    @autoreleasepool {
        for (NSNumber *request in @[@0, @231, @903]) {
            TbMetrics m = {.gpuMHz = request.intValue};
            puts(gpuDisplayLabel(&m).UTF8String);
        }
    }
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "gpu_label"
            subprocess.run([
                "clang", "-fobjc-arc", "-fblocks", "-Wall", "-Werror",
                "-I", str(STATUS), "-x", "objective-c", "-", "-o", str(exe),
                "-framework", "AppKit", "-framework", "QuartzCore",
                "-framework", "ApplicationServices", "-framework", "IOKit",
            ], input=harness, text=True, check=True)
            for lang, marker in (("en", "req"), ("zh-Hans", "请求"), ("zh-Hant", "请求")):
                with self.subTest(lang=lang):
                    out = subprocess.check_output([exe, lang], text=True)
                    missing, low, high = out.splitlines()
                    self.assertNotIn("903", missing)
                    self.assertNotIn("MHz", missing)
                    self.assertIn("—", missing)
                    for label in (missing, low, high):
                        self.assertIn(marker, label)
                    self.assertIn("231MHz", low)
                    self.assertIn("903MHz", high)


if __name__ == "__main__":
    unittest.main()
