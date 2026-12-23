// SPDX-License-Identifier: Apache-2.0
// Novatek NT36523N / NT36523 (and NT36532 fallback) SPI host-download + 109-byte point-data protocol
// for Lenovo Legion Y700 Gen 3 (TB321FU). Verified bit-for-bit against stock vendor_dlkm nvt_36xxx.ko.
#ifndef TB321FU_NVT_PROTOCOL_H
#define TB321FU_NVT_PROTOCOL_H
#include <stdint.h>
#include <stddef.h>

#define TB_NVT_TRANSFER_LEN       (15 * 1024)
#define TB_NVT_POINT_FRAME_LEN    109
#define TB_NVT_MAX_PARTITIONS     64
#define TB_NVT_READ_MAX           8192
#define TB_NVT_MAX_FINGERS        10

#define TB_NVT_ERR_BUS            (-5)
#define TB_NVT_ERR_PARAM          (-22)
#define TB_NVT_ERR_FW             (-8)
#define TB_NVT_ERR_CHIP           (-19)
#define TB_NVT_ERR_TIMEOUT        (-110)

struct tb_nvt_bus {
    void *ctx;
    int (*xfer)(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len);
    void (*delay_ms)(void *ctx, unsigned ms);
    int (*xfer_split)(void *ctx, const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len);
};

struct tb_nvt_reg { uint32_t addr; uint8_t mask; };

struct tb_nvt_map {
    const char *name;
    uint32_t event_buf, boot_rdy, tx_auto_copy_en, spi_dma_tx_info;
    uint32_t ilm_des, ilm_length, dlm_des, dlm_length;
    uint32_t g_ilm_checksum, g_dlm_checksum, r_ilm_checksum, r_dlm_checksum, bld_ilm_dlm_crc;
    uint32_t auto_copy_magic_addr;   // 0x03F7D0 on NT36523N (0 on NT36523 / NT36532)
    uint32_t auto_copy_wait_addr;    // 0x03F7F1 (spi_dma_tx_info) for auto_copy=1, 0x1FC925 for auto_copy=2
    uint8_t  auto_copy_cmd;          // 0x69 for NT36523/NT36523N (auto_copy=1), 0x56 for NT36532 (auto_copy=2)
    uint8_t  hw_crc;                 // 2 = 3-byte length (both NT36523 & NT36532)
    struct tb_nvt_reg enb_casc;
};

struct tb_nvt_chip {
    const struct tb_nvt_bus *bus;
    uint8_t *scratch;                // >= TB_NVT_TRANSFER_LEN + 8
    uint8_t *rxbuf;                  // >= TB_NVT_READ_MAX + 2
    const struct tb_nvt_map *map;
    uint32_t chip_ver_trim, swrst_sif;
    int cascade;
    uint8_t id[6];
    unsigned dl_attempt, dl_stage;
    int dl_rc;
    uint8_t dl_wait_value;
    uint8_t dl_reset_state[5];
    unsigned dl_polls;
    uint8_t crc_flags;
    uint32_t crc_bin[2], crc_golden[2], crc_result[2];
    int crc_valid;
    unsigned reset_retries;
};

struct tb_nvt_fw_partition {
    char name[12];
    uint32_t bin_addr, sram_addr, size, crc;
};

struct tb_nvt_fw {
    const uint8_t *data;
    size_t size;
    unsigned count;
    int cascade_2nd_header;
    int cascade_dlm_magic;           // fw[0x29] & 1: NT36523N zero-DLM + 0x00aa3235 -> 0x03F7D0
    struct tb_nvt_fw_partition part[TB_NVT_MAX_PARTITIONS];
};

struct tb_nvt_fw_info {
    uint8_t fw_ver, fw_type;
    uint8_t x_num, y_num;
    uint16_t abs_x_max, abs_y_max, pid;
    int defaulted;
};

struct tb_nvt_point {
    uint16_t x, y;
};

struct tb_nvt_pt_state {
    uint16_t mask;
    struct tb_nvt_point slots[TB_NVT_MAX_FINGERS];
};

struct tb_nvt_pt_changes {
    uint16_t down, move, up;
};

enum tb_nvt_decode_status {
    TB_NVT_DEC_OK = 0,
    TB_NVT_DEC_SPECIAL = 1,
    TB_NVT_DEC_INTEGRITY = 2,
    TB_NVT_DEC_DUPLICATE = 3,
    TB_NVT_DEC_PARAM = 4,
};

uint32_t tb_nvt_crc32_words(const uint8_t *data, size_t len, size_t avail);
int tb_nvt_set_page(struct tb_nvt_chip *c, uint32_t addr);
int tb_nvt_write(struct tb_nvt_chip *c, uint32_t addr, const uint8_t *data, size_t len);
int tb_nvt_write_byte(struct tb_nvt_chip *c, uint32_t addr, uint8_t value);
int tb_nvt_read(struct tb_nvt_chip *c, uint32_t addr, uint8_t *out, size_t len);

int tb_nvt_fw_parse(struct tb_nvt_fw *fw, const uint8_t *data, size_t size);
int tb_nvt_identify(struct tb_nvt_chip *c);
int tb_nvt_download_firmware(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw);
int tb_nvt_read_bld_crc(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw);
int tb_nvt_get_fw_info(struct tb_nvt_chip *c, struct tb_nvt_fw_info *info);
int tb_nvt_start_point_scanning(struct tb_nvt_chip *c, struct tb_nvt_fw_info *info);
int tb_nvt_read_point_frame(struct tb_nvt_chip *c, uint8_t *frame109);
int tb_nvt_decode_point_109(const uint8_t *frame109, uint16_t max_x, uint16_t max_y,
                            struct tb_nvt_pt_state *state, struct tb_nvt_pt_changes *changes);

#endif
