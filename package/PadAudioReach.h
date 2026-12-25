/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD2404 (SM8650) AudioReach APM commands for Secondary TDM speaker playback
 * (8 slots x 32-bit @ 48 kHz -> 6x AW88261 smart PAs).
 * Hardware parameters extracted verbatim from bound OPD2404 acdb_cal.acdb:
 *   MODULE_ID_TDM_SINK (0x0700100E)
 *   PARAM_ID_TDM_INTF_CFG (0x0800101B): LPAIF=0, SECONDARY=1, SHORT_SYNC|INTERNAL,
 *     slot_mask=0xff, num_slots=8, slot_width=32, delay=0, invert=0
 *   PARAM_ID_HW_EP_MF_CFG (0x08001017): 48000 Hz, 32-bit, 8 channels, fixed-point
 *   PARAM_ID_FRAME_SIZE_FACTOR (0x08001018): 1
 *   PARAM_ID_HW_EP_DMA_DATA_ALIGN (0x0800106A): 2 (MSB aligned)
 */
#ifndef PAD_AUDIOREACH_H
#define PAD_AUDIOREACH_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PAD_AR_APM_IID 1u
#define PAD_AR_OP_GRAPH_OPEN 0x01001000u
#define PAD_AR_OP_GRAPH_PREPARE 0x01001001u
#define PAD_AR_OP_GRAPH_START 0x01001002u
#define PAD_AR_OP_GRAPH_STOP 0x01001003u
#define PAD_AR_OP_GRAPH_CLOSE 0x01001004u
#define PAD_AR_OP_SET_CFG 0x01001006u
#define PAD_AR_OP_MEM_MAP 0x0100100Cu
#define PAD_AR_OP_MEM_UNMAP 0x0100100Du
#define PAD_AR_OP_MEM_MAP_DONE 0x02001001u
#define PAD_AR_OP_WRITE 0x0400100Au
#define PAD_AR_OP_WRITE_DONE 0x05001004u
#define PAD_AR_OP_READ 0x0400100Bu
#define PAD_AR_OP_READ_DONE 0x05001005u

#define PAD_AR_MOD_WR_SHMEM 0x07001000u
#define PAD_AR_MOD_RD_SHMEM 0x07001001u
#define PAD_AR_MOD_PCM_CNV 0x07001003u
#define PAD_AR_MOD_PCM_ENC 0x07001004u
#define PAD_AR_MOD_PCM_DEC 0x07001005u
#define PAD_AR_MOD_TDM_SINK 0x0700100Eu
#define PAD_AR_MOD_CODEC_DMA_SINK 0x07001023u
#define PAD_AR_MOD_CODEC_DMA_SOURCE 0x07001024u
#define PAD_AR_MOD_DP_SINK 0x07001069u

#define PAD_AR_SG_PLAY 0x4001u
#define PAD_AR_SG_CAPTURE 0x4003u
#define PAD_AR_SG_DP_PLAY 0x4004u
#define PAD_AR_SG_SPEAKER 0x4005u
#define PAD_AR_SG_MIC 0x4007u
#define PAD_AR_SG_DP_DEV 0x4008u
#define PAD_AR_SG_HPH_PLAY 0x4009u
#define PAD_AR_SG_HPH_DEV 0x400Au
#define PAD_AR_IID_PLAY_SHMEM 0x6001u
#define PAD_AR_IID_PLAY_DEC 0x6002u
#define PAD_AR_IID_PLAY_CNV 0x6003u
#define PAD_AR_IID_SPEAKER_TDM 0x6051u
#define PAD_AR_IID_MIC_DMA 0x6070u
#define PAD_AR_IID_CAP_CNV 0x6022u
#define PAD_AR_IID_CAP_ENC 0x6023u
#define PAD_AR_IID_CAP_SHMEM 0x6024u
#define PAD_AR_IID_DP_SHMEM 0x6010u
#define PAD_AR_IID_DP_DEC 0x6011u
#define PAD_AR_IID_DP_CNV 0x6012u
#define PAD_AR_IID_DP_SINK 0x6013u
#define PAD_AR_IID_HPH_SHMEM 0x6030u
#define PAD_AR_IID_HPH_DEC 0x6031u
#define PAD_AR_IID_HPH_CNV 0x6032u
#define PAD_AR_IID_HPH_SINK 0x6033u

#define PAD_AR_PRM_IID 2u
#define PAD_AR_OP_PRM_REQUEST 0x0100100Fu
#define PAD_AR_OP_PRM_RELEASE 0x01001010u
#define PAD_AR_OP_PRM_REQUEST_DONE 0x02001002u
#define PAD_AR_OP_PRM_RELEASE_DONE 0x02001003u
#define PAD_AR_CLK_TX_CORE_MCLK 0x30cu
#define PAD_AR_CLK_VA_CORE_MCLK 0x307u
#define PAD_AR_CLK_RX_CORE_MCLK 0x30eu
#define PAD_AR_CLK_RX_CORE_NPL_MCLK 0x30fu
#define PAD_AR_CLK_RX_CORE_TX_MCLK 0x312u
#define PAD_AR_CLK_RX_CORE_TX_2X_MCLK 0x313u
#define PAD_AR_CLK_RX_CORE_MCLK2_2X 0x318u
#define PAD_AR_HW_MACRO 1u
#define PAD_AR_HW_DCODEC 2u

typedef struct {
    uint32_t rate;
    uint16_t bits;
    uint16_t channels;
} PadArFormat;

typedef struct {
    uint32_t opcode, token, src_port;
    uint32_t result_opcode, status;
    uint32_t handle;
    uint64_t address;
    uint32_t data_bytes, offset;
} PadArAnswer;

enum {
    PadArUnknown = 0,
    PadArBasicResult = 1,
    PadArMapped = 2,
    PadArWriteDone = 3,
    PadArReadDone = 4,
    PadArFrameworkState = 5,
    PadArPrmDone = 6,
    PadArBad = -1
};

uint32_t pad_ar_open_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_speaker_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_open_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_playback_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_config_playback_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_open_mic_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_mic_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f, uint32_t channel_mask);
uint32_t pad_ar_open_capture_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_capture_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_open_dp_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_dp_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f, uint32_t dptx_idx);
uint32_t pad_ar_open_dp_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_dp_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_config_dp_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_open_hph_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_hph_device(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f, uint32_t channel_mask);
uint32_t pad_ar_open_hph_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token);
uint32_t pad_ar_config_hph_stream(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_config_hph_shmem(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, const PadArFormat *f);
uint32_t pad_ar_graph_command(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t opcode, uint32_t sg);
uint32_t pad_ar_map(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t bytes);
uint32_t pad_ar_unmap(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t handle);
uint32_t pad_ar_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t pad_ar_dp_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t pad_ar_hph_write(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t pad_ar_read(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint64_t address, uint32_t handle, uint32_t bytes);
uint32_t pad_ar_prm_clock_attr(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t clock_id, uint32_t hz, uint32_t attribute);
uint32_t pad_ar_prm_vote(uint8_t *out, uint32_t capacity, uint32_t port, uint32_t token, uint32_t block, int enable);
int pad_ar_parse(const uint8_t *in, uint32_t length, PadArAnswer *a);

#ifdef __cplusplus
}
#endif
#endif
