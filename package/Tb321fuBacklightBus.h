// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU LCD. One KTZ8866, qupv3_se10 (wrap2, engine 2). No pin or power sequencing.
#pragma once
#include "GeniI2c.h"

enum {
    TB_BL_ADDRESS = 0x11,
    TB_BL_LO = 0x04, TB_BL_HI = 0x05, TB_BL_ENABLE = 0x08,
    TB_BL_ON = 1u << 6,
    TB_BL_MAX = 2047u,
    TB_BL_STATUS = 0x40,
    TB_BL_ACTIVE = (1u << 12) | 1u
};

typedef void (*TbBlDelay)(unsigned us);

typedef struct {
    GeniI2c se;
    TbBlDelay delay;
    unsigned completed;
    uint8_t allowed;
} TbBlBus;

static inline int tb_bl_pin_ready(uint32_t sda, uint32_t scl, uint32_t en, uint32_t level) {
    // The controller owns GPIO 8 and 9 (function 1). HWEN is an asserted GPIO output.
    return ((sda >> 2) & 15u) == 1 && ((scl >> 2) & 15u) == 1 &&
           ((en >> 2) & 15u) == 0 && (en & (1u << 9)) && (level & 2u);
}

// All measured working SE10 handoffs on this board: I2C fw 3.04, divider 2,
// high/low/cycle = 5/12/24. Do not guess for other firmware or clocks.
// 0 inherited, 1 appeared during the settling interval, 2 restored and verified.
static inline int tb_bl_timing(const GeniIo *io, void (*sleep_ms)(unsigned)) {
    const uint32_t stock = 0x503018u;
    for (unsigned n=0; n<=8; ++n) {
        if (io->read(io->ctx, GENI_FW_REVISION) != 0x304u ||
            io->read(io->ctx, GENI_CLK_CFG) != 0x21u ||
            io->read(io->ctx, GENI_IF_DISABLE) != 0u) return -1;
        if ((io->read(io->ctx, TB_BL_STATUS) & TB_BL_ACTIVE) ||
            GENI_TX_FIFO_WORDS(io->read(io->ctx, GENI_TX_FIFO_STATUS)) ||
            GENI_RX_FIFO_WORDS(io->read(io->ctx, GENI_RX_FIFO_STATUS))) return -2;
        uint32_t value=io->read(io->ctx, GENI_SCL_COUNTERS);
        if (value==stock) return n ? 1 : 0;
        if (value) return -3;
        // SE_GENI_IOS: require both inputs high before any local setup.
        uint32_t lines=io->read(io->ctx, 0x908);
        if (lines==~0u || (lines&3u)!=3u) return -4;
        if (n!=8) sleep_ms(25);
    }
    if (io->read(io->ctx, GENI_SCL_COUNTERS) ||
        (io->read(io->ctx, TB_BL_STATUS) & TB_BL_ACTIVE)) return -5;
    io->write(io->ctx, GENI_SCL_COUNTERS, stock);
    return io->read(io->ctx, GENI_SCL_COUNTERS) == stock ? 2 : -6;
}

static inline int tb_bl_prepare(TbBlBus *bus, const GeniIo *io, TbBlDelay delay) {
    bus->allowed = 0;
    bus->completed = 0;
    bus->delay = delay;
    if ((io->read(io->ctx, TB_BL_STATUS) & TB_BL_ACTIVE) ||
        GENI_TX_FIFO_WORDS(io->read(io->ctx, GENI_TX_FIFO_STATUS)) ||
        GENI_RX_FIFO_WORDS(io->read(io->ctx, GENI_RX_FIFO_STATUS))) return -1;
    if (geni_i2c_prepare(&bus->se, io, TB_BL_ADDRESS, 0)) return -2;
    bus->allowed = 1;
    return 0;
}

// Poll in the board worker only. Advance to cancel/abort on a missed deadline.
// After a fault, never issue a second transfer in the same boot.
static inline int tb_bl_wait(TbBlBus *bus) {
    for (unsigned phase = 0; phase < 3; ++phase) {
        for (unsigned i = 0; i < 2000; ++i) {
            int state = geni_i2c_poll(&bus->se);
            if (state == GeniDone) {
                ++bus->completed;
                return 0;
            }
            if (state == GeniFailed) goto failed;
            bus->delay(10);
        }
        if (geni_i2c_timeout(&bus->se) == GeniFailed) break;
    }
failed:
    bus->allowed = 0;
    return -1;
}

static inline int tb_bl_read(TbBlBus *bus, unsigned reg, uint8_t *out) {
    if (!bus->allowed || bus->se.address != TB_BL_ADDRESS ||
        (reg != TB_BL_LO && reg != TB_BL_HI && reg != TB_BL_ENABLE)) return -1;
    if (geni_i2c_start_read(&bus->se, (uint8_t)reg) || tb_bl_wait(bus)) return -2;
    *out = bus->se.data;
    return 0;
}

static inline int tb_bl_level(TbBlBus *bus, unsigned *level) {
    uint8_t lo, hi;
    if (tb_bl_read(bus, TB_BL_LO, &lo) || tb_bl_read(bus, TB_BL_HI, &hi)) return -1;
    *level = ((unsigned)hi << 3) | (lo & 7u);
    return 0;
}

static inline int tb_bl_initial(TbBlBus *bus, unsigned *level, uint8_t *enable) {
    unsigned first = 0, second = 0;
    if (tb_bl_read(bus, TB_BL_ENABLE, enable) || !(*enable & TB_BL_ON) || *enable == 0xff) return -1;
    if (tb_bl_level(bus, &first) || tb_bl_level(bus, &second) || first != second || !first) return -2;
    *level = first;
    return 0;
}

// A bounded, timed test only. Preserve bits 2:0 and all other registers.
static inline int tb_bl_high(TbBlBus *bus, unsigned level) {
    if (!bus->allowed || bus->se.address != TB_BL_ADDRESS || level < 8 || level > TB_BL_MAX) return -1;
    if (geni_i2c_start_write(&bus->se, TB_BL_HI, (uint8_t)(level >> 3)) || tb_bl_wait(bus)) return -2;
    return 0;
}

static inline int tb_bl_pulse(TbBlBus *bus, unsigned start, unsigned *dim, unsigned *restored,
                              void (*sleep_ms)(unsigned)) {
    if (start < 512 || start > TB_BL_MAX) return -1;
    if (tb_bl_high(bus, start - 64)) return -2;
    sleep_ms(150);
    if (tb_bl_level(bus, dim)) return -3;
    // Always restore a responsive controller, including a mismatched read.
    if (tb_bl_high(bus, start)) return -4;
    sleep_ms(150);
    if (tb_bl_level(bus, restored)) return -5;
    return *dim == start - 64 && *restored == start ? 0 : -6;
}

// Keep a visible panel at the lower end of the slider. Power switching is separate.
enum { TB_BL_MIN = 64u };
static inline unsigned tb_bl_clamp(int32_t n) {
    return n < TB_BL_MIN ? TB_BL_MIN : n > TB_BL_MAX ? TB_BL_MAX : (unsigned)n;
}

static inline unsigned tb_bl_fade(unsigned from, unsigned to, unsigned i, unsigned steps) {
    if (!steps || i >= steps) return to;
    return (from * (steps - i) + to * i + steps/2) / steps;
}

static inline int tb_bl_set(TbBlBus *bus, unsigned goal) {
    if (!bus->allowed || bus->se.address != TB_BL_ADDRESS || goal < TB_BL_MIN || goal > TB_BL_MAX) return -1;
    uint8_t old;
    if (tb_bl_read(bus, TB_BL_LO, &old)) return -2;
    const uint8_t low = (uint8_t)((old & 0xf8u) | (goal & 7u));
    if (low != old && (geni_i2c_start_write(&bus->se, TB_BL_LO, low) || tb_bl_wait(bus))) return -3;
    if (tb_bl_high(bus, goal)) return -4;
    unsigned actual = 0;
    if (tb_bl_level(bus, &actual) || actual != goal) {
        bus->allowed = 0;
        return -5;
    }
    return 0;
}

// Explicit KTZ8866 enable-bit sleep/wake power switch (preserves all other bits in TB_BL_ENABLE 0x08).
static inline int tb_bl_set_power(TbBlBus *bus, int on, unsigned restoreGoal) {
    if (!bus->allowed || bus->se.address != TB_BL_ADDRESS) return -1;
    uint8_t en = 0;
    if (tb_bl_read(bus, TB_BL_ENABLE, &en)) return -2;
    const uint8_t targetEn = on ? (uint8_t)(en | TB_BL_ON) : (uint8_t)(en & ~TB_BL_ON);
    if (targetEn != en) {
        if (geni_i2c_start_write(&bus->se, TB_BL_ENABLE, targetEn) || tb_bl_wait(bus)) return -3;
        uint8_t rb = 0;
        if (tb_bl_read(bus, TB_BL_ENABLE, &rb) || rb != targetEn) {
            bus->allowed = 0;
            return -4;
        }
    }
    if (on && restoreGoal >= TB_BL_MIN && restoreGoal <= TB_BL_MAX) {
        return tb_bl_set(bus, restoreGoal);
    }
    return 0;
}
