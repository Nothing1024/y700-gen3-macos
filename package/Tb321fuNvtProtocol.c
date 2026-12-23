// SPDX-License-Identifier: Apache-2.0
// Novatek NT36523N / NT36523 / NT36532 host-download and 109-byte point-data implementation for TB321FU.
#include "Tb321fuNvtProtocol.h"
#include <string.h>

#define NVT_EVENT_HOST_CMD         0x50u
#define NVT_EVENT_RESET_COMPLETE   0x60u
#define NVT_EVENT_FWINFO           0x78u
#define NVT_RESET_STATE_INIT       0xa0u
#define NVT_RESET_STATE_MAX        0xafu
#define NVT_HOST_CMD_ENABLE_CRC    0xaeu
#define NVT_ENG_RST_ADDR           0x7FFF80u

// Exact memory maps verified from stock Lenovo TB321FU vendor_dlkm nvt_36xxx.ko:
static const struct tb_nvt_map kMapNt36523N = {
    .name = "NT36523N",
    .event_buf = 0x02FD00u, .boot_rdy = 0x03F10Du, .tx_auto_copy_en = 0x03F7E8u, .spi_dma_tx_info = 0x03F7F1u,
    .ilm_des = 0x03F128u, .ilm_length = 0x03F118u, .dlm_des = 0x03F12Cu, .dlm_length = 0x03F130u,
    .g_ilm_checksum = 0x03F100u, .g_dlm_checksum = 0x03F104u,
    .r_ilm_checksum = 0x03F120u, .r_dlm_checksum = 0x03F124u, .bld_ilm_dlm_crc = 0x03F133u,
    .auto_copy_magic_addr = 0x03F7D0u,
    .auto_copy_wait_addr  = 0x03F7F1u,
    .auto_copy_cmd = 0x69u,
    .hw_crc = 2u,
    .enb_casc = {0x03F02Cu, 0x01u},
};

static const struct tb_nvt_map kMapNt36523 = {
    .name = "NT36523",
    .event_buf = 0x02FE00u, .boot_rdy = 0x03F10Du, .tx_auto_copy_en = 0x03F7E8u, .spi_dma_tx_info = 0x03F7F1u,
    .ilm_des = 0x03F128u, .ilm_length = 0x03F118u, .dlm_des = 0x03F12Cu, .dlm_length = 0x03F130u,
    .g_ilm_checksum = 0x03F100u, .g_dlm_checksum = 0x03F104u,
    .r_ilm_checksum = 0x03F120u, .r_dlm_checksum = 0x03F124u, .bld_ilm_dlm_crc = 0x03F133u,
    .auto_copy_magic_addr = 0u,
    .auto_copy_wait_addr  = 0x03F7F1u,
    .auto_copy_cmd = 0x69u,
    .hw_crc = 2u,
    .enb_casc = {0x03F02Cu, 0x01u},
};

static const struct tb_nvt_map kMapNt36532 = {
    .name = "NT36532",
    .event_buf = 0x125800u, .boot_rdy = 0x1FB50Du, .tx_auto_copy_en = 0x1FC925u, .spi_dma_tx_info = 0x1FC914u,
    .ilm_des = 0x1FB528u, .ilm_length = 0x1FB518u, .dlm_des = 0x1FB52Cu, .dlm_length = 0x1FB530u,
    .g_ilm_checksum = 0x1FB500u, .g_dlm_checksum = 0x1FB504u,
    .r_ilm_checksum = 0x1FB520u, .r_dlm_checksum = 0x1FB524u, .bld_ilm_dlm_crc = 0x1FB533u,
    .auto_copy_magic_addr = 0u,
    .auto_copy_wait_addr  = 0x1FC925u,
    .auto_copy_cmd = 0x56u,
    .hw_crc = 2u,
    .enb_casc = {0x1FB12Cu, 0x01u},
};

static int bus_write(struct tb_nvt_chip *c, size_t len) {
    if (len > TB_NVT_TRANSFER_LEN + 1u) return TB_NVT_ERR_PARAM;
    c->scratch[0] |= 0x80u;
    return c->bus->xfer(c->bus->ctx, c->scratch, NULL, len) ? TB_NVT_ERR_BUS : 0;
}

static void nvt_delay(struct tb_nvt_chip *c, unsigned ms) {
    if (c->bus->delay_ms) c->bus->delay_ms(c->bus->ctx, ms);
}

int tb_nvt_set_page(struct tb_nvt_chip *c, uint32_t addr) {
    c->scratch[0] = 0xffu;
    c->scratch[1] = (uint8_t)((addr >> 15) & 0xffu);
    c->scratch[2] = (uint8_t)((addr >> 7) & 0xffu);
    return bus_write(c, 3);
}

int tb_nvt_write(struct tb_nvt_chip *c, uint32_t addr, const uint8_t *data, size_t len) {
    if (!len || len > TB_NVT_TRANSFER_LEN) return TB_NVT_ERR_PARAM;
    int r = tb_nvt_set_page(c, addr);
    if (r) return r;
    c->scratch[0] = (uint8_t)(addr & 0x7fu);
    memcpy(c->scratch + 1, data, len);
    return bus_write(c, len + 1);
}

int tb_nvt_write_byte(struct tb_nvt_chip *c, uint32_t addr, uint8_t value) {
    return tb_nvt_write(c, addr, &value, 1);
}

static int read_at(struct tb_nvt_chip *c, uint32_t offset7, uint8_t *out, size_t len) {
    if (!len || len > TB_NVT_READ_MAX) return TB_NVT_ERR_PARAM;
    if (c->bus->xfer_split) {
        const uint8_t hdr[2] = {(uint8_t)(offset7 & 0x7fu), 0x00u};
        if (!c->bus->xfer_split(c->bus->ctx, hdr, sizeof(hdr), out, len)) return 0;
        return TB_NVT_ERR_BUS;
    }
    memset(c->scratch, 0, len + 2);
    c->scratch[0] = (uint8_t)(offset7 & 0x7fu);
    if (c->bus->xfer(c->bus->ctx, c->scratch, c->rxbuf, len + 2)) return TB_NVT_ERR_BUS;
    memcpy(out, c->rxbuf + 2, len);
    return 0;
}

int tb_nvt_read(struct tb_nvt_chip *c, uint32_t addr, uint8_t *out, size_t len) {
    int r = tb_nvt_set_page(c, addr);
    if (r) return r;
    return read_at(c, addr & 0x7fu, out, len);
}

uint32_t tb_nvt_crc32_words(const uint8_t *data, size_t len, size_t avail) {
    uint32_t checksum = 0xffffffffu;
    size_t words = (len + 4u) / 4u;
    for (size_t i = 0; i < words; ++i) {
        uint32_t w = 0;
        for (unsigned b = 0; b < 4u; ++b) {
            size_t at = i * 4u + b;
            if (at < avail) w |= (uint32_t)data[at] << (8u * b);
        }
        checksum ^= w;
        for (unsigned j = 0; j < 32u; ++j)
            checksum = (checksum & 0x80000000u) ? ((checksum << 1) ^ 0x04c11db7u) : (checksum << 1);
    }
    return checksum;
}

static int word_at(const uint8_t *d, size_t size, size_t pos, uint32_t *out) {
    if (pos > size || size - pos < 4u) return TB_NVT_ERR_FW;
    *out = (uint32_t)d[pos] | ((uint32_t)d[pos + 1] << 8) | ((uint32_t)d[pos + 2] << 16) | ((uint32_t)d[pos + 3] << 24);
    return 0;
}

int tb_nvt_fw_parse(struct tb_nvt_fw *fw, const uint8_t *d, size_t size) {
    memset(fw, 0, sizeof(*fw));
    fw->data = d;
    fw->size = size;
    uint32_t end = 0;
    if (size < 0x40u || word_at(d, size, 0, &end) || end < 0x30u || end > size) return TB_NVT_ERR_FW;
    fw->cascade_2nd_header = (d[0x20] & 0x02u) >> 1;
    fw->cascade_dlm_magic  = (d[0x29] & 0x01u);
    unsigned info_sec_num = 0;
    uint32_t pos = 0x30u;
    if (fw->cascade_2nd_header) {
        while (pos < end / 2u) { ++info_sec_num; pos += 0x10u; }
        info_sec_num += 1u;
    } else {
        while (pos < end) { ++info_sec_num; pos += 0x10u; }
    }
    unsigned ovly_info = (d[0x28] & 0x10u) >> 4;
    unsigned ovly_sec_num = ovly_info ? (d[0x28] & 0x0fu) : 0u;
    const unsigned ilm_dlm_num = 2u;
    unsigned partition = ilm_dlm_num + ovly_sec_num + info_sec_num;
    if (partition > TB_NVT_MAX_PARTITIONS) return TB_NVT_ERR_FW;
    fw->count = partition;
    int find_bin_header = 0;
    for (unsigned list = 0; list < partition; ++list) {
        struct tb_nvt_fw_partition *p = &fw->part[list];
        if (list < ilm_dlm_num) {
            if (word_at(d, size, 0u + list * 12u, &p->bin_addr) ||
                word_at(d, size, 4u + list * 12u, &p->sram_addr) ||
                word_at(d, size, 8u + list * 12u, &p->size) ||
                word_at(d, size, 0x18u + list * 4u, &p->crc))
                return TB_NVT_ERR_FW;
            if ((uint64_t)p->bin_addr + p->size > size) return TB_NVT_ERR_FW;
            if (!p->crc) p->crc = tb_nvt_crc32_words(d + p->bin_addr, p->size, size - p->bin_addr);
            memcpy(p->name, list == 0 ? "ILM" : "DLM", 4);
        } else if (list < ilm_dlm_num + info_sec_num) {
            if (!find_bin_header) pos = 0x30u + 0x10u * (list - ilm_dlm_num);
            else if (fw->cascade_2nd_header) pos = end - 0x10u;
            if (word_at(d, size, pos, &p->sram_addr) ||
                word_at(d, size, pos + 4u, &p->size) ||
                word_at(d, size, pos + 8u, &p->bin_addr) ||
                word_at(d, size, pos + 12u, &p->crc))
                return TB_NVT_ERR_FW;
            if (p->bin_addr < end && p->size != 0u) {
                memcpy(p->name, "Header", 7);
                find_bin_header = 1;
            } else {
                p->name[0] = 'I'; p->name[1] = 'n'; p->name[2] = 'f'; p->name[3] = 'o';
                p->name[4] = '-'; p->name[5] = (char)('0' + ((list - ilm_dlm_num) % 10u)); p->name[6] = 0;
            }
        } else {
            pos = fw->part[1].bin_addr + 0x10u * (list - ilm_dlm_num - info_sec_num);
            if (word_at(d, size, pos, &p->sram_addr) ||
                word_at(d, size, pos + 4u, &p->size) ||
                word_at(d, size, pos + 8u, &p->bin_addr) ||
                word_at(d, size, pos + 12u, &p->crc))
                return TB_NVT_ERR_FW;
            memcpy(p->name, "Ovly", 5);
        }
        if ((uint64_t)p->bin_addr + p->size > size) return TB_NVT_ERR_FW;
    }
    return 0;
}

static int write_sram(struct tb_nvt_chip *c, const uint8_t *fw, uint32_t sram, uint32_t size, uint32_t bin) {
    while (size) {
        uint32_t len = size < TB_NVT_TRANSFER_LEN ? size : TB_NVT_TRANSFER_LEN;
        int r = tb_nvt_write(c, sram, fw + bin, len);
        if (r) return r;
        sram += len;
        bin += len;
        if (size <= len) break;
        size -= len;
    }
    return 0;
}

static int write_firmware(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw) {
    for (unsigned i = 0; i < fw->count; ++i) {
        const struct tb_nvt_fw_partition *p = &fw->part[i];
        if (!p->size) continue;
        uint32_t size = p->size + 1u;
        if ((uint64_t)p->bin_addr + size > fw->size) size = p->size;
        int r = write_sram(c, fw->data, p->sram_addr, size, p->bin_addr);
        if (r) return r;
    }
    return 0;
}

static int write_2(struct tb_nvt_chip *c, uint32_t addr, uint32_t v) {
    uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)};
    return tb_nvt_write(c, addr, b, 2);
}

static int write_3(struct tb_nvt_chip *c, uint32_t addr, uint32_t v) {
    uint8_t b[3] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16)};
    return tb_nvt_write(c, addr, b, 3);
}

static int write_4(struct tb_nvt_chip *c, uint32_t addr, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    return tb_nvt_write(c, addr, b, 4);
}

static int bootloader_reset(struct tb_nvt_chip *c) {
    int r = tb_nvt_write_byte(c, c->swrst_sif, 0x69u);
    nvt_delay(c, 5);
    return r;
}

static int set_bld_crc(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw) {
    const struct tb_nvt_map *m = c->map;
    int r;
    if ((r = write_3(c, m->ilm_des, fw->part[0].sram_addr))) return r;
    if (m->hw_crc == 1u) { if ((r = write_2(c, m->ilm_length, fw->part[0].size))) return r; }
    else                 { if ((r = write_3(c, m->ilm_length, fw->part[0].size))) return r; }
    if ((r = write_4(c, m->g_ilm_checksum, fw->part[0].crc))) return r;

    if ((r = write_3(c, m->dlm_des, fw->part[1].sram_addr))) return r;
    if (m->hw_crc == 1u) { if ((r = write_2(c, m->dlm_length, fw->part[1].size))) return r; }
    else                 { if ((r = write_3(c, m->dlm_length, fw->part[1].size))) return r; }
    if ((r = write_4(c, m->g_dlm_checksum, fw->part[1].crc))) return r;
    return 0;
}

static int wait_auto_copy(struct tb_nvt_chip *c) {
    for (unsigned i = 0; i < 200u; ++i) {
        uint8_t v = 0xffu;
        int r = tb_nvt_read(c, c->map->auto_copy_wait_addr, &v, 1);
        if (r) return r;
        c->dl_wait_value = v;
        c->dl_polls = i + 1u;
        if (!v) return 0;
        nvt_delay(c, 1);
    }
    return TB_NVT_ERR_TIMEOUT;
}

static int fw_crc_enable(struct tb_nvt_chip *c) {
    uint8_t clear[6] = {0};
    int r = tb_nvt_write(c, c->map->event_buf + NVT_EVENT_RESET_COMPLETE, clear, sizeof(clear));
    if (r) return r;
    uint8_t cmd[2] = {NVT_HOST_CMD_ENABLE_CRC, 0x00u};
    return tb_nvt_write(c, c->map->event_buf + NVT_EVENT_HOST_CMD, cmd, sizeof(cmd));
}

static int check_reset_state(struct tb_nvt_chip *c) {
    unsigned max = c->reset_retries ? c->reset_retries : 20u;
    for (unsigned retry = 0; retry <= max; ++retry) {
        uint8_t b[6] = {0};
        int r = tb_nvt_read(c, c->map->event_buf + NVT_EVENT_RESET_COMPLETE, b, 5);
        if (r) return r;
        memcpy(c->dl_reset_state, b, 5);
        c->dl_polls = retry + 1u;
        if (b[0] >= NVT_RESET_STATE_INIT && b[0] <= NVT_RESET_STATE_MAX) return 0;
        nvt_delay(c, 10);
    }
    return TB_NVT_ERR_TIMEOUT;
}

int tb_nvt_identify(struct tb_nvt_chip *c) {
    static const struct { uint32_t trim, swrst; } kProbes[2] = {
        {0x03F004u, 0x03F0FEu},  // NT36523 / NT36523N (TB321FU primary)
        {0x1FB104u, 0x1FB43Eu},  // NT36532 fallback
    };
    int r = tb_nvt_write_byte(c, NVT_ENG_RST_ADDR, 0x5Au);
    if (r) return r;
    nvt_delay(c, 12);

    for (unsigned p = 0; p < 2u; ++p) {
        c->chip_ver_trim = kProbes[p].trim;
        c->swrst_sif = kProbes[p].swrst;
        uint8_t id[6] = {0};
        for (unsigned retry = 0; retry < 5u; ++retry) {
            if ((r = bootloader_reset(c))) return r;
            if ((r = tb_nvt_set_page(c, c->chip_ver_trim))) return r;
            memset(c->scratch, 0, 7);
            c->scratch[0] = (uint8_t)(c->chip_ver_trim & 0x7fu);
            if ((r = bus_write(c, 7))) return r;
            if ((r = read_at(c, c->chip_ver_trim & 0x7fu, id, 6))) return r;
            memcpy(c->id, id, 6);
            if (p == 0 && id[3] == 0x23u && id[4] == 0x65u && id[5] == 0x03u) {
                c->map = (id[0] == 0x17u) ? &kMapNt36523N : &kMapNt36523;
                uint8_t casc = 0;
                if ((r = tb_nvt_read(c, c->map->enb_casc.addr, &casc, 1))) return r;
                c->cascade = (casc & c->map->enb_casc.mask) == 0u;
                return 0;
            }
            if (p == 1 && id[3] == 0x32u && id[4] == 0x65u && id[5] == 0x03u) {
                c->map = &kMapNt36532;
                uint8_t casc = 0;
                if ((r = tb_nvt_read(c, c->map->enb_casc.addr, &casc, 1))) return r;
                c->cascade = (casc & c->map->enb_casc.mask) == 0u;
                return 0;
            }
            nvt_delay(c, 10);
        }
    }
    return TB_NVT_ERR_CHIP;
}

int tb_nvt_read_bld_crc(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw) {
    if (!c->map || fw->count < 2u) return TB_NVT_ERR_PARAM;
    uint8_t b[4] = {0};
    int r = tb_nvt_read(c, c->map->bld_ilm_dlm_crc, b, 1);
    if (r) return r;
    c->crc_flags = b[0];
    const uint32_t g[2] = {c->map->g_ilm_checksum, c->map->g_dlm_checksum};
    const uint32_t res[2] = {c->map->r_ilm_checksum, c->map->r_dlm_checksum};
    for (unsigned i = 0; i < 2u; ++i) {
        if ((r = tb_nvt_read(c, g[i], b, 4))) return r;
        c->crc_golden[i] = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        if ((r = tb_nvt_read(c, res[i], b, 4))) return r;
        c->crc_result[i] = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
        c->crc_bin[i] = fw->part[i].crc;
    }
    c->crc_valid = 1;
    return 0;
}

int tb_nvt_download_firmware(struct tb_nvt_chip *c, const struct tb_nvt_fw *fw) {
    if (!c->map || fw->count < 2u || !fw->part[0].size || !fw->part[1].size) return TB_NVT_ERR_PARAM;
    int ret = 0;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        c->dl_attempt = attempt + 1u;
#define NVT_STAGE(n, expr) do { c->dl_stage = (n); if ((ret = (expr))) { c->dl_rc = ret; goto next; } } while (0)
        NVT_STAGE(1, bootloader_reset(c));
        NVT_STAGE(2, set_bld_crc(c, fw));
        if (fw->cascade_2nd_header) {
            if (fw->cascade_dlm_magic && c->map->auto_copy_magic_addr) {
                uint8_t zeros[32] = {0};
                NVT_STAGE(31, tb_nvt_write(c, fw->part[1].sram_addr, zeros, sizeof(zeros)));
                NVT_STAGE(32, write_4(c, c->map->auto_copy_magic_addr, 0x00aa3235u));
            }
            NVT_STAGE(3, tb_nvt_write_byte(c, c->map->tx_auto_copy_en, c->map->auto_copy_cmd));
            NVT_STAGE(4, write_firmware(c, fw));
            NVT_STAGE(5, wait_auto_copy(c));
        } else {
            NVT_STAGE(4, write_firmware(c, fw));
        }
        NVT_STAGE(6, fw_crc_enable(c));
        NVT_STAGE(7, tb_nvt_write_byte(c, c->map->boot_rdy, 1u));
        nvt_delay(c, 5);
        NVT_STAGE(8, check_reset_state(c));
        c->dl_stage = 0;
        return 0;
next:
        ;
#undef NVT_STAGE
    }
    (void)tb_nvt_read_bld_crc(c, fw);
    return ret ? ret : TB_NVT_ERR_TIMEOUT;
}

int tb_nvt_get_fw_info(struct tb_nvt_chip *c, struct tb_nvt_fw_info *info) {
    uint8_t b[38];
    memset(info, 0, sizeof(*info));
    for (int attempt = 0; attempt < 4; ++attempt) {
        int r = tb_nvt_read(c, c->map->event_buf + NVT_EVENT_FWINFO, b, sizeof(b));
        if (r) return r;
        if ((uint8_t)(b[0] + b[1]) != 0xffu) { nvt_delay(c, 5); continue; }
        info->fw_ver = b[0];
        info->x_num = b[2];
        info->y_num = b[3];
        info->abs_x_max = (uint16_t)(((unsigned)b[4] << 8) | b[5]);
        info->abs_y_max = (uint16_t)(((unsigned)b[6] << 8) | b[7]);
        info->fw_type = b[13];
        info->pid = (uint16_t)(((unsigned)b[35] << 8) | b[34]);
        return 0;
    }
    info->defaulted = 1;
    return TB_NVT_ERR_FW;
}

int tb_nvt_start_point_scanning(struct tb_nvt_chip *c, struct tb_nvt_fw_info *info) {
    if (!c->map) return TB_NVT_ERR_PARAM;
    int info_err = tb_nvt_get_fw_info(c, info);
    if (info_err == TB_NVT_ERR_BUS) return info_err;
    int r = tb_nvt_set_page(c, c->map->event_buf);
    return r ? r : info_err;
}

int tb_nvt_read_point_frame(struct tb_nvt_chip *c, uint8_t *frame109) {
    if (!c || !frame109) return TB_NVT_ERR_PARAM;
    frame109[0] = 0;
    return read_at(c, 0, frame109 + 1, TB_NVT_POINT_FRAME_LEN - 1u);
}

int tb_nvt_decode_point_109(const uint8_t *b, uint16_t max_x, uint16_t max_y,
                            struct tb_nvt_pt_state *state, struct tb_nvt_pt_changes *changes) {
    if (!b || !state || !changes) return TB_NVT_DEC_PARAM;
    int recovery = 1, handshake = 1;
    for (unsigned i = 1u; i <= 6u; ++i) {
        recovery &= (b[i] == 0xfdu || b[i] == 0xfeu);
        handshake &= (b[i] == 0x77u);
    }
    if (recovery || handshake) return TB_NVT_DEC_SPECIAL;

    unsigned checksum = 0;
    for (unsigned i = 1u; i <= 65u; ++i) checksum += b[i];
    if (checksum & 0xffu) return TB_NVT_DEC_INTEGRITY;

    struct tb_nvt_pt_state next;
    struct tb_nvt_pt_changes change;
    memset(&next, 0, sizeof(next));
    memset(&change, 0, sizeof(change));

    for (unsigned i = 0; i < TB_NVT_MAX_FINGERS; ++i) {
        const uint8_t *r = b + 1u + 6u * i;
        const unsigned id = r[0] >> 3;
        const unsigned status = r[0] & 7u;
        if (!id || id > TB_NVT_MAX_FINGERS || (status != 1u && status != 2u)) continue;
        const uint16_t x = (uint16_t)(((unsigned)r[1] << 8) | r[2]);
        const uint16_t y = (uint16_t)(((unsigned)r[3] << 8) | r[4]);
        if (x > max_x || y > max_y) continue;
        const unsigned slot = id - 1u;
        const uint16_t bit = (uint16_t)(1u << slot);
        if (next.mask & bit) return TB_NVT_DEC_DUPLICATE;
        next.mask |= bit;
        next.slots[slot].x = x;
        next.slots[slot].y = y;
        if (!(state->mask & bit)) change.down |= bit;
        else if (x != state->slots[slot].x || y != state->slots[slot].y) change.move |= bit;
    }
    change.up = (uint16_t)(state->mask & ~next.mask);
    *changes = change;
    *state = next;
    return TB_NVT_DEC_OK;
}
