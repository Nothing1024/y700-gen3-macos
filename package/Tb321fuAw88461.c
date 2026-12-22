/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "Tb321fuAw88461.h"

/* Two Awinic AW88461 (PID 0x2308) smart amplifiers on TB321FU QUP2 SE0 (0x00880000):
 *   ch0 (Left) : I2C 0x34, reset GPIO 120, Secondary TDM slot 0 (reg06=0x25e8, reg07=0x5000, reg08=0x3560)
 *   ch1 (Right): I2C 0x37, reset GPIO 128, Secondary TDM slot 1 (reg06=0x29e8, reg07=0x5111, reg08=0x3568)
 */
const Tb321fuAwAmpInfo tb321fu_aw_amps[TB321FU_AW_AMPS] = {
    { 0x34u, 120u, 0u, 0x25e8u, 0x5000u, 0x3560u },
    { 0x37u, 128u, 1u, 0x29e8u, 0x5111u, 0x3568u },
};

typedef struct { uint8_t reg; uint16_t val; } RegPair;

/* Common 70 registers verbatim from TB321FU 1.5.10.184 aw882xx_acf.bin (Music prof=10).
 * Per-amp registers (0x04, 0x06, 0x07, 0x08) are written explicitly in tb321fu_aw_init_amp(). */
static const RegPair kCommonRegs[] = {
    { 0x03u, 0xffffu }, { 0x05u, 0xc030u },
    { 0x09u, 0x3940u }, { 0x0au, 0x0030u }, { 0x0bu, 0x01e0u }, { 0x0cu, 0x0064u },
    { 0x0du, 0x1c1bu }, { 0x0eu, 0x95e0u }, { 0x0fu, 0xd010u }, { 0x10u, 0xc8aau },
    { 0x11u, 0x9700u }, { 0x12u, 0x02a9u }, { 0x13u, 0x2100u }, { 0x14u, 0x4a25u },
    { 0x15u, 0xa1bfu }, { 0x16u, 0x8210u }, { 0x17u, 0x9007u }, { 0x18u, 0x9108u },
    { 0x19u, 0x2522u }, { 0x1au, 0x120cu }, { 0x1bu, 0x3000u }, { 0x1cu, 0x2880u },
    { 0x1du, 0x0246u }, { 0x1eu, 0x2311u }, { 0x1fu, 0xaa0bu },
    { 0x30u, 0x6b1du }, { 0x31u, 0x4119u }, { 0x32u, 0xd841u }, { 0x33u, 0x6ca6u },
    { 0x34u, 0x1d65u }, { 0x35u, 0xc25cu }, { 0x36u, 0x7841u }, { 0x37u, 0x1009u },
    { 0x38u, 0x0040u }, { 0x3au, 0x5ca8u }, { 0x3bu, 0x7fe7u }, { 0x3cu, 0x0f7fu },
    { 0x3du, 0xb232u }, { 0x3eu, 0xe033u }, { 0x3fu, 0x0462u },
    { 0x50u, 0x2000u }, { 0x51u, 0xf913u }, { 0x52u, 0xc800u }, { 0x53u, 0x00ffu },
    { 0x54u, 0x00e7u }, { 0x55u, 0x3018u }, { 0x56u, 0x1f08u }, { 0x57u, 0x0202u },
    { 0x58u, 0x3800u }, { 0x59u, 0x347bu }, { 0x5au, 0x0309u }, { 0x5bu, 0xc11bu },
    { 0x5cu, 0xd2ffu }, { 0x5du, 0x7c39u }, { 0x5eu, 0x0050u }, { 0x5fu, 0x1549u },
    { 0x60u, 0x0a14u }, { 0x61u, 0xbcccu }, { 0x62u, 0x5081u }, { 0x63u, 0x603au },
    { 0x64u, 0x4844u }, { 0x65u, 0x6982u }, { 0x66u, 0x8473u }, { 0x67u, 0x801bu },
    { 0x68u, 0xa208u }, { 0x69u, 0x8cc9u }, { 0x6au, 0x49d9u }, { 0x6bu, 0x6fcau },
    { 0x6cu, 0x1860u }, { 0x6du, 0x7a22u },
};

int tb321fu_aw_init_amp(const Tb321fuAwIo *io, unsigned idx, uint16_t *chip_id_out)
{
    if (!io || idx >= TB321FU_AW_AMPS) return -1;
    const Tb321fuAwAmpInfo *a = &tb321fu_aw_amps[idx];
    uint16_t id = 0;
    if (io->read16(io->ctx, a->addr, TB321FU_AW_REG_ID, &id) != 0) return -2;
    if (chip_id_out) *chip_id_out = id;
    if (id != TB321FU_AW_CHIP_ID_2308 && id != TB321FU_AW_CHIP_ID_2113) return -3;

    /* Soft reset */
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_ID, 0x55aau) != 0) return -4;
    io->sleep_ms(io->ctx, 2);

    /* Apply TB321FU ACF profile in idle/muted/I2S-disabled state */
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, TB321FU_AW_SYSCTRL_IDLE) != 0) return -6;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_I2SCTRL1, a->reg06) != 0) return -6;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_I2SCTRL2, a->reg07) != 0) return -6;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_I2SCTRL3, a->reg08) != 0) return -6;

    for (unsigned i = 0; i < sizeof(kCommonRegs) / sizeof(kCommonRegs[0]); ++i) {
        if (io->write16(io->ctx, a->addr, kCommonRegs[i].reg, kCommonRegs[i].val) != 0) return -7;
    }
    return 0;
}

int tb321fu_aw_power_up_amp(const Tb321fuAwIo *io, unsigned idx, uint16_t *sysst_out)
{
    if (!io || idx >= TB321FU_AW_AMPS) return -1;
    const Tb321fuAwAmpInfo *a = &tb321fu_aw_amps[idx];
    uint16_t st = 0, dummy = 0;

    /* Enable I2SEN and clear PWDN while keeping AMPPD and HMUTE asserted */
    uint16_t ctrl = TB321FU_AW_SYSCTRL_ACTIVE | TB321FU_AW_SYSCTRL_AMPPD | TB321FU_AW_SYSCTRL_HMUTE;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, ctrl) != 0) return -2;
    io->sleep_ms(io->ctx, 2);

    /* Wait for PLLS | CLKS (0x0011) in SYSST */
    int pll_ok = 0;
    for (unsigned i = 0; i < 15; ++i) {
        if (io->read16(io->ctx, a->addr, TB321FU_AW_REG_SYSST, &st) == 0 &&
            (st & TB321FU_AW_SYSST_PLL_MASK) == TB321FU_AW_SYSST_PLL_MASK) {
            pll_ok = 1;
            break;
        }
        io->sleep_ms(io->ctx, 2);
    }

    /* Clear AMPPD to enable boost and Class-D output stage */
    ctrl &= (uint16_t)~TB321FU_AW_SYSCTRL_AMPPD;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, ctrl) != 0) return -3;
    io->sleep_ms(io->ctx, 2);

    for (unsigned i = 0; i < 10; ++i) {
        if (io->read16(io->ctx, a->addr, TB321FU_AW_REG_SYSST, &st) == 0 &&
            (st & TB321FU_AW_SYSST_ST_MASK) == TB321FU_AW_SYSST_ST_MASK) {
            break;
        }
        io->sleep_ms(io->ctx, 2);
    }

    /* Clear HMUTE -> exact ACF active SYSCTRL (0xe2c0) */
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, TB321FU_AW_SYSCTRL_ACTIVE) != 0) return -4;
    (void)io->read16(io->ctx, a->addr, TB321FU_AW_REG_SYSINT, &dummy);
    if (sysst_out) *sysst_out = st;
    return pll_ok ? 0 : -5;
}

int tb321fu_aw_power_down_amp(const Tb321fuAwIo *io, unsigned idx)
{
    if (!io || idx >= TB321FU_AW_AMPS) return -1;
    const Tb321fuAwAmpInfo *a = &tb321fu_aw_amps[idx];

    uint16_t ctrl = TB321FU_AW_SYSCTRL_ACTIVE | TB321FU_AW_SYSCTRL_HMUTE;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, ctrl) != 0) return -2;
    io->sleep_ms(io->ctx, 5);

    ctrl |= TB321FU_AW_SYSCTRL_AMPPD;
    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, ctrl) != 0) return -3;
    io->sleep_ms(io->ctx, 2);

    if (io->write16(io->ctx, a->addr, TB321FU_AW_REG_SYSCTRL, TB321FU_AW_SYSCTRL_IDLE) != 0) return -4;
    return 0;
}

int tb321fu_aw_read_status(const Tb321fuAwIo *io, unsigned idx, uint16_t *sysst, uint16_t *sysint)
{
    if (!io || idx >= TB321FU_AW_AMPS) return -1;
    const Tb321fuAwAmpInfo *a = &tb321fu_aw_amps[idx];
    if (sysst && io->read16(io->ctx, a->addr, TB321FU_AW_REG_SYSST, sysst) != 0) return -2;
    if (sysint && io->read16(io->ctx, a->addr, TB321FU_AW_REG_SYSINT, sysint) != 0) return -3;
    return 0;
}
