// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU / SM8650P MDSS DPU clock & RPMh SVS power management.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void tb321fu_dpu_power_init(void);
bool tb321fu_dpu_power_holds_mmcx(void);
unsigned tb321fu_dpu_power_report(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif
