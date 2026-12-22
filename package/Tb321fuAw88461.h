/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB321FU (kirby) 2x Awinic AW88461 (PID 0x2308) smart speaker amplifier driver.
 * Register tables extracted verbatim from TB321FU 1.5.10.184 aw882xx_acf.bin (Music prof=10)
 * and control bitfields verified against aw882xx_dlkm.ko aw882xx_init PID 0x2308 branch.
 */
#ifndef TB321FU_AW88461_H
#define TB321FU_AW88461_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define TB321FU_AW_AMPS 2u
#define TB321FU_AW_CHIP_ID_2308 0x2308u
#define TB321FU_AW_CHIP_ID_2113 0x2113u

#define TB321FU_AW_REG_ID       0x00u
#define TB321FU_AW_REG_SYSST    0x01u
#define TB321FU_AW_REG_SYSINT   0x02u
#define TB321FU_AW_REG_SYSCTRL  0x04u
#define TB321FU_AW_REG_I2SCTRL1 0x06u
#define TB321FU_AW_REG_I2SCTRL2 0x07u
#define TB321FU_AW_REG_I2SCTRL3 0x08u

/* Verified against TB321FU aw882xx_dlkm.ko (aw882xx_init PID 0x2308) & aw882xx_acf.bin:
 *   ACF active SYSCTRL (0x04) = 0xe2c0 (I2SEN=bit13=0x2000, PWDN=bit0, AMPPD=bit1, HMUTE=bit8)
 *   SYSST (0x01): PLL_CHECK = 0x0011 (PLLS|CLKS), ST_CHECK = 0x0211 (PLLS|CLKS|SWS)
 */
#define TB321FU_AW_SYSCTRL_ACTIVE 0xe2c0u
#define TB321FU_AW_SYSCTRL_PWDN   0x0001u
#define TB321FU_AW_SYSCTRL_AMPPD  0x0002u
#define TB321FU_AW_SYSCTRL_HMUTE  0x0100u
#define TB321FU_AW_SYSCTRL_I2SEN  0x2000u
#define TB321FU_AW_SYSCTRL_IDLE   ((TB321FU_AW_SYSCTRL_ACTIVE & ~TB321FU_AW_SYSCTRL_I2SEN) | \
                                   TB321FU_AW_SYSCTRL_PWDN | TB321FU_AW_SYSCTRL_AMPPD | TB321FU_AW_SYSCTRL_HMUTE)

#define TB321FU_AW_SYSST_PLL_MASK 0x0101u
#define TB321FU_AW_SYSST_ST_MASK  0x0301u

typedef struct {
    uint8_t addr;         /* 7-bit I2C address on QUP2 SE0 (0x00880000): 0x34 Left, 0x37 Right */
    uint8_t reset_gpio;   /* TLMM GPIO 120 (Left), GPIO 128 (Right) */
    uint8_t tdm_slot;     /* Secondary TDM RX slot: 0 (Left), 1 (Right) */
    uint16_t reg06;       /* I2SCTRL1 */
    uint16_t reg07;       /* I2SCTRL2 */
    uint16_t reg08;       /* I2SCTRL3 */
} Tb321fuAwAmpInfo;

typedef struct {
    void *ctx;
    int (*read16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t *out);
    int (*write16)(void *ctx, uint8_t addr, uint8_t reg, uint16_t val);
    void (*sleep_ms)(void *ctx, uint32_t ms);
} Tb321fuAwIo;

extern const Tb321fuAwAmpInfo tb321fu_aw_amps[TB321FU_AW_AMPS];

int tb321fu_aw_init_amp(const Tb321fuAwIo *io, unsigned idx, uint16_t *chip_id_out);
int tb321fu_aw_power_up_amp(const Tb321fuAwIo *io, unsigned idx, uint16_t *sysst_out);
int tb321fu_aw_power_down_amp(const Tb321fuAwIo *io, unsigned idx);
int tb321fu_aw_read_status(const Tb321fuAwIo *io, unsigned idx, uint16_t *sysst, uint16_t *sysint);

#ifdef __cplusplus
}
#endif
#endif
