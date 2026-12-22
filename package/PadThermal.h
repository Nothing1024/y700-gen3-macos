// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU / SM8650P TSENS v2 thermal sensor layout and macOS AppleSMCSensorDispatcher (mTPL) types.
// Hardware bases & sensor assignments on SM8650:
//   TSENS0: TM 0x0c228000 (15 sensors: aoss-0, cpuss-0..3, cpu-2-0..2-2 [d3], cpu-1-0..1-1 [d1])
//   TSENS1: TM 0x0c229000 (16 sensors: aoss-1, cpu-1-2-0..2 [d2 X4], cpu-0-0..0-1 [d0], nsp, video, ddr, cam)
//   TSENS2: TM 0x0c22a000 (13 sensors: aoss-2, gpuss-0..7, mdmss-0..3)
#ifndef TB321FU_PAD_THERMAL_H
#define TB321FU_PAD_THERMAL_H

#include <stdint.h>
#include <stddef.h>

enum {
    PAD_THERMAL_CONTROLLERS = 3,
    PAD_THERMAL_MAX_SENSORS = 16,
    PAD_THERMAL_TM_STATUS = 0xa0,
    PAD_THERMAL_STATUS_TEMP_MASK = 0xfff,
    PAD_THERMAL_STATUS_VALID = 1u << 21,
    PAD_THERMAL_STATUS_FLAGS_SHIFT = 16,
    PAD_THERMAL_STATUS_FLAGS_MASK = 0x1f,
    PAD_THERMAL_WINDOW = 0x200,
    PAD_THERMAL_READ_TRIES = 3,
    PAD_THERMAL_NONE = INT32_MIN,
};

enum {
    PAD_TG_CPU_D0 = 0, // 2x Cortex-A520 (cpu 0,1)
    PAD_TG_CPU_D1,     // 2x Cortex-A720-low (cpu 5,6)
    PAD_TG_CPU_D2,     // 1x Cortex-X4 Prime (cpu 7)
    PAD_TG_CPU_D3,     // 3x Cortex-A720-high (cpu 2,3,4)
    PAD_TG_CPUSS,
    PAD_TG_GPU,
    PAD_TG_MODEM,
    PAD_TG_OTHER,
    PAD_THERMAL_GROUPS
};

static const uint64_t pad_thermal_tm_base[PAD_THERMAL_CONTROLLERS] = {
    0x0c228000ULL, 0x0c229000ULL, 0x0c22a000ULL
};
static const uint8_t pad_thermal_sensor_count[PAD_THERMAL_CONTROLLERS] = { 15, 16, 13 };

static const char *const pad_thermal_group_name[PAD_THERMAL_GROUPS] = {
    "d0", "d1", "d2", "d3", "cpuss", "gpu", "modem", "other"
};

static const uint8_t pad_thermal_group_of[PAD_THERMAL_CONTROLLERS][PAD_THERMAL_MAX_SENSORS] = {
    // TSENS0 (15 sensors): aoss-0, cpuss-0..3, cpu-2-0-0..2-2-1 (d3), cpu-1-0-0..1-1-1 (d1)
    {
        PAD_TG_OTHER,
        PAD_TG_CPUSS, PAD_TG_CPUSS, PAD_TG_CPUSS, PAD_TG_CPUSS,
        PAD_TG_CPU_D3, PAD_TG_CPU_D3, PAD_TG_CPU_D3, PAD_TG_CPU_D3, PAD_TG_CPU_D3, PAD_TG_CPU_D3,
        PAD_TG_CPU_D1, PAD_TG_CPU_D1, PAD_TG_CPU_D1, PAD_TG_CPU_D1,
        PAD_TG_OTHER
    },
    // TSENS1 (16 sensors): aoss-1, cpu-1-2-0..2 (d2 X4), cpu-0-0..0-1 (d0), nsp x6, video, ddr, cam x2
    {
        PAD_TG_OTHER,
        PAD_TG_CPU_D2, PAD_TG_CPU_D2, PAD_TG_CPU_D2,
        PAD_TG_CPU_D0, PAD_TG_CPU_D0,
        PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER,
        PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER
    },
    // TSENS2 (13 sensors): aoss-2, gpuss-0..7, mdmss-0..3
    {
        PAD_TG_OTHER,
        PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU, PAD_TG_GPU,
        PAD_TG_MODEM, PAD_TG_MODEM, PAD_TG_MODEM, PAD_TG_MODEM,
        PAD_TG_OTHER, PAD_TG_OTHER, PAD_TG_OTHER
    }
};

static inline int32_t pad_thermal_status_mc(uint32_t status)
{
    const uint32_t field = status & PAD_THERMAL_STATUS_TEMP_MASK;
    const int32_t tenths = (field & 0x800u) ? (int32_t)field - 0x1000 : (int32_t)field;
    return tenths * 100;
}

static inline int pad_thermal_pick(const uint32_t *status, unsigned reads, int32_t *mc)
{
    for (unsigned i = 0; i < reads; ++i) {
        if (status[i] & PAD_THERMAL_STATUS_VALID) {
            *mc = pad_thermal_status_mc(status[i]);
            return 1;
        }
    }
    for (unsigned i = 1; i < reads; ++i) {
        if ((status[i] & PAD_THERMAL_STATUS_TEMP_MASK) == (status[i - 1] & PAD_THERMAL_STATUS_TEMP_MASK)) {
            *mc = pad_thermal_status_mc(status[i]);
            return 1;
        }
    }
    return 0;
}

#ifdef __cplusplus
extern "C" {
#endif

extern volatile uint32_t tb321fu_thermal_stage;
extern volatile uint32_t tb321fu_thermal_samples;
extern volatile int32_t tb321fu_thermal_now[PAD_THERMAL_GROUPS];
extern volatile int32_t tb321fu_thermal_peak[PAD_THERMAL_GROUPS];
extern volatile uint32_t tb321fu_thermal_over_crit;
extern volatile uint32_t tb321fu_thermal_crit_active;
extern volatile uint32_t tb321fu_lpm_enabled;
extern volatile uint32_t tb321fu_cpu_speed_limit_pct;
extern volatile int32_t tb321fu_battery_temp_mc __attribute__((weak_import));

void tb321fu_thermal_start(void);
void tb321fu_thermal_sample(void);
unsigned tb321fu_thermal_report(char *out, size_t size);

void tb321fu_thermal_level_start(void);
void tb321fu_thermal_level_tick(void);
unsigned tb321fu_thermal_level_report(char *out, size_t size);

void tb321fu_cpufreq_start(void);
unsigned tb321fu_cpufreq_report(char *out, size_t size);

#ifdef __cplusplus
}
#endif

#endif // TB321FU_PAD_THERMAL_H
