// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared GCC 0x00152010 QUP2 clock vote RMW helper across Backlight (1<<6), Audio AW88461 (1<<4), and BT SE6 (1<<10).
#pragma once
#include <stdint.h>
#include "PadPlatformLock.h"

static inline uint32_t tb321fu_qup2_vote_enable(volatile uint32_t *gccBase, uint32_t bits) {
    PadPlatformGuard guard(PadPlatformResource::Qup2Vote);
    const uint32_t prev = gccBase[0x52010u / 4u];
    const uint32_t next = prev | bits;
    if (next != prev) {
        gccBase[0x52010u / 4u] = next;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    return prev;
}
