// SPDX-License-Identifier: BSD-2-Clause-Patent
// Coordinated APSS RSC DRV2 (TCS 2) RPMh vote aggregator for TB321FU / SM8650P.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    OPD2404_RPMH_CLIENT_DPU    = 0,
    OPD2404_RPMH_CLIENT_CAMERA = 1,
    OPD2404_RPMH_CLIENT_IRIS   = 2,
    OPD2404_RPMH_CLIENT_CPU    = 3,
    OPD2404_RPMH_CLIENT_ADSP   = 4,
    OPD2404_RPMH_CLIENT_COUNT  = 5,
};

typedef struct {
    uint32_t address;
    uint32_t unit;
    uint16_t width;
    uint8_t vcd;
    uint8_t level_count;
    uint16_t levels[16];
} Opd2404RpmhInfo;

uint32_t opd2404_rpmh_merge_write(unsigned client, uint32_t addr, uint32_t rawWord);
bool opd2404_rpmh_lookup(const char *name, Opd2404RpmhInfo *out);
uint32_t opd2404_rpmh_arc_index(const Opd2404RpmhInfo *info, uint32_t level);
uint32_t opd2404_rpmh_encode_bcm(const Opd2404RpmhInfo *info, uint64_t abKbps,
                                 uint64_t ibKbps, uint32_t busWidth, bool commit);
bool opd2404_rpmh_send(unsigned client, const uint32_t *addrs, const uint32_t *vals,
                       unsigned count);
unsigned opd2404_rpmh_report(char *buf, size_t size);

#ifdef __cplusplus
}
#endif
