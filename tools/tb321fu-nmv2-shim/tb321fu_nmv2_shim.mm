// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU board constructor shim linked into NativeAdrenoMetal.bundle.
// Honors `ci-mps=0` in kern.bootargs by setting CI_ENABLE_MPS=0 before CoreImage initializes,
// avoiding slow MetalPerformanceShaders blur fallbacks on Adreno 750v2.
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

__attribute__((constructor)) static void tb321fu_nmv2_honor_ci_mps_bootarg(void) {
    char ba[2048];
    size_t len = sizeof(ba) - 1u;
    memset(ba, 0, sizeof(ba));
    if (sysctlbyname("kern.bootargs", ba, &len, NULL, 0) == 0 && len > 0u) {
        ba[len < sizeof(ba) ? len : sizeof(ba) - 1u] = '\0';
        const char *p = strstr(ba, "ci-mps=0");
        if (p != NULL && (p == ba || p[-1] == ' ' || p[-1] == '\t') &&
            (p[8] == '\0' || p[8] == ' ' || p[8] == '\t')) {
            (void)setenv("CI_ENABLE_MPS", "0", 0);
        }
    }
}
