// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-metal + host-testable core logic for TB321FU single-partition boot_b
// GKI Boot v4 Dual-Boot Switcher (macOS 27.3 + Stock Android 16).
// Strict-alignment safe for ARMv8 MMU-off (Device-nGnRnE) execution.
#ifndef TB321FU_DUALBOOT_CORE_H_
#define TB321FU_DUALBOOT_CORE_H_

#include <stddef.h>
#include <stdint.h>

#define DB_MANIFEST_MAGIC 0x3130424432334254ULL /* "TB32DB01" LE */
#define DB_MANIFEST_VERSION 1u
#define DB_STUB_SIZE 0x10000u       /* 64 KiB */
#define DB_MANIFEST_OFFSET 0xFC00u  /* Fixed trailer slot inside 64 KiB stub */

#define DB_OS_MACOS   0u
#define DB_OS_ANDROID 1u

#define DB_FLAG_SKIP_MENU (1u << 0)

/* Recovery initrd threshold:
 * On TB321FU (GKI v4), vendor_boot_b ramdisk is 8.24 MiB and init_boot_b
 * partition is hard-capped at 8.00 MiB (total normal initrd <= 16.24 MiB;
 * live normal boot is ~10.0 MiB). Stock recovery_b ramdisk is 15.42 MiB
 * (total recovery initrd = 23.66 MiB). 18 MiB gives >1.7 MiB margin above
 * the physical init_boot partition limit and >5.6 MiB below stock recovery. */
#define DB_RECOVERY_INITRD_THRESHOLD (18u * 1024u * 1024u)

#define DB_FDT_MAGIC     0xD00DFEEDu
#define DB_FDT_BEGIN_NODE 1u
#define DB_FDT_END_NODE   2u
#define DB_FDT_PROP       3u
#define DB_FDT_NOP        4u
#define DB_FDT_END        9u

struct db_manifest {
  uint64_t magic;
  uint32_t version;
  uint32_t default_os;
  uint32_t timeout_ms;
  uint32_t flags;
  uint64_t macos_off;
  uint64_t macos_size;
  uint64_t android_lz4_off;
  uint64_t android_lz4_size;
  uint64_t android_raw_size;
  uint32_t android_crc32;
  uint32_t manifest_crc32;
};
_Static_assert(sizeof(struct db_manifest) == 72u, "db_manifest must be 72 bytes");

enum db_boot_kind {
  DB_KIND_NORMAL   = 0,
  DB_KIND_RECOVERY = 1,
  DB_KIND_CHARGER  = 2
};

struct db_fdt_info {
  int fdt_valid;
  uint64_t initrd_start;
  uint64_t initrd_end;
  const char *bootargs;
  uint32_t bootargs_len;
  const char *bootconfig;
  uint32_t bootconfig_len;
  enum db_boot_kind kind;
};

/* ---- Strict-alignment safe scalar readers ---- */

static inline uint16_t db_rd16_le(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t db_rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t db_rd32_be(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t db_rd64_be(const uint8_t *p) {
  return ((uint64_t)db_rd32_be(p) << 32) | (uint64_t)db_rd32_be(p + 4);
}

/* ---- IEEE 802.3 CRC32 (matches Python zlib.crc32) ---- */

static inline uint32_t db_crc32_step_byte(uint32_t crc, uint8_t b) {
  crc ^= (uint32_t)b;
  for (int i = 0; i < 8; ++i) {
    uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
    crc = (crc >> 1) ^ (0xEDB88320u & mask);
  }
  return crc;
}

/* Uses a 256-entry stack LUT and 64-bit aligned loads to minimize MMU-off
 * Device-nGnRnE DRAM transactions (8x fewer reads on 33 MiB kernel). */
static inline uint32_t db_crc32(const void *data, size_t len) {
  uint32_t lut[256];
  for (uint32_t i = 0; i < 256u; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) {
      c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    lut[i] = c;
  }
  const uint8_t *p = (const uint8_t *)data;
  uint32_t crc = 0xFFFFFFFFu;
  while (len > 0 && (((uintptr_t)p & 7u) != 0u)) {
    crc = lut[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    --len;
  }
  while (len >= 8u) {
    uint64_t w = *(const uint64_t *)p;
    crc = lut[(crc ^ (uint8_t)(w)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 8)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 16)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 24)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 32)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 40)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 48)) & 0xFFu] ^ (crc >> 8);
    crc = lut[(crc ^ (uint8_t)(w >> 56)) & 0xFFu] ^ (crc >> 8);
    p += 8;
    len -= 8;
  }
  while (len > 0) {
    crc = lut[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    --len;
  }
  return ~crc;
}

static inline int db_manifest_valid(const struct db_manifest *m) {
  if (!m) return 0;
  if (m->magic != DB_MANIFEST_MAGIC) return 0;
  if (m->version != DB_MANIFEST_VERSION) return 0;
  if (m->default_os > DB_OS_ANDROID) return 0;
  if (m->macos_off < DB_STUB_SIZE || (m->macos_off & 0xFFFu) != 0u) return 0;
  if (m->macos_size == 0u || (m->macos_size & 0xFu) != 0u) return 0;
  if (m->android_lz4_off < m->macos_off + m->macos_size || (m->android_lz4_off & 0xFFFu) != 0u) return 0;
  if (m->android_lz4_size < 11u || m->android_raw_size < 64u) return 0;
  uint32_t expected = db_crc32(m, offsetof(struct db_manifest, manifest_crc32));
  return expected == m->manifest_crc32;
}

/* ---- Bounded ASCII helpers ---- */

static inline int db_streq(const char *a, const char *b) {
  while (*a && *b) {
    if (*a != *b) return 0;
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

static inline int db_mem_contains(const char *hay, uint32_t hay_len, const char *needle) {
  if (!hay || !needle) return 0;
  uint32_t nlen = 0;
  while (needle[nlen]) ++nlen;
  if (nlen == 0u || nlen > hay_len) return 0;
  for (uint32_t i = 0; i + nlen <= hay_len; ++i) {
    uint32_t j = 0;
    while (j < nlen && hay[i + j] == needle[j]) ++j;
    if (j == nlen) return 1;
  }
  return 0;
}

static inline int db_text_has_mode(const char *buf, uint32_t len, const char *mode) {
  if (!buf || len == 0u) return 0;
  /* Matches both kernel cmdline ("androidboot.mode=charger") and bootconfig
   * ("androidboot.mode = \"charger\"" or "androidboot.mode=charger"). */
  const char *key = "androidboot.mode";
  uint32_t klen = 16u;
  uint32_t mlen = 0u;
  while (mode[mlen]) ++mlen;
  for (uint32_t i = 0; i + klen < len; ++i) {
    uint32_t j = 0;
    while (j < klen && buf[i + j] == key[j]) ++j;
    if (j != klen) continue;
    uint32_t p = i + klen;
    while (p < len && (buf[p] == ' ' || buf[p] == '\t')) ++p;
    if (p >= len || buf[p] != '=') continue;
    ++p;
    while (p < len && (buf[p] == ' ' || buf[p] == '\t' || buf[p] == '"')) ++p;
    if (p + mlen > len) continue;
    uint32_t k = 0;
    while (k < mlen && buf[p + k] == mode[k]) ++k;
    if (k == mlen) {
      if (p + mlen == len) return 1;
      char c = buf[p + mlen];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '"' || c == '\0') return 1;
    }
  }
  return 0;
}

/* ---- FDT /chosen + #BOOTCONFIG\n inspector ---- */

static inline void db_inspect_fdt(const void *fdt_ptr, int inspect_initrd_mem,
                                  struct db_fdt_info *out) {
  out->fdt_valid = 0;
  out->initrd_start = 0;
  out->initrd_end = 0;
  out->bootargs = NULL;
  out->bootargs_len = 0;
  out->bootconfig = NULL;
  out->bootconfig_len = 0;
  out->kind = DB_KIND_NORMAL;

  if (!fdt_ptr) return;
  const uint8_t *fdt = (const uint8_t *)fdt_ptr;
  if (db_rd32_be(fdt + 0) != DB_FDT_MAGIC) return;

  uint32_t totalsize = db_rd32_be(fdt + 4);
  uint32_t off_struct = db_rd32_be(fdt + 8);
  uint32_t off_strings = db_rd32_be(fdt + 12);
  uint32_t size_strings = db_rd32_be(fdt + 32);
  uint32_t size_struct = db_rd32_be(fdt + 36);

  if (totalsize < 40u || totalsize > 32u * 1024u * 1024u) return;
  if (off_struct >= totalsize || off_strings >= totalsize) return;
  if (size_struct > totalsize - off_struct) return;
  if (size_strings > totalsize - off_strings) return;

  out->fdt_valid = 1;

  uint32_t pos = off_struct;
  uint32_t end = off_struct + size_struct;
  int depth = 0;
  int in_chosen = 0;

  while (pos + 4u <= end) {
    uint32_t tok = db_rd32_be(fdt + pos);
    pos += 4u;
    if (tok == DB_FDT_BEGIN_NODE) {
      const char *name = (const char *)(fdt + pos);
      uint32_t nlen = 0;
      while (pos + nlen < end && name[nlen] != '\0') ++nlen;
      if (pos + nlen >= end) break;
      ++depth;
      if (depth == 2 && db_streq(name, "chosen")) {
        in_chosen = 1;
      }
      pos = (pos + nlen + 1u + 3u) & ~3u;
    } else if (tok == DB_FDT_END_NODE) {
      if (depth == 2 && in_chosen) in_chosen = 0;
      if (depth > 0) --depth;
    } else if (tok == DB_FDT_PROP) {
      if (pos + 8u > end) break;
      uint32_t plen = db_rd32_be(fdt + pos);
      uint32_t nameoff = db_rd32_be(fdt + pos + 4u);
      pos += 8u;
      if (plen > end - pos) break;
      if (in_chosen && depth == 2 && nameoff < size_strings) {
        const char *pname = (const char *)(fdt + off_strings + nameoff);
        /* Ensure string is NUL-terminated within strings block */
        uint32_t slen = 0;
        while (nameoff + slen < size_strings && pname[slen] != '\0') ++slen;
        if (nameoff + slen < size_strings) {
          if (db_streq(pname, "bootargs")) {
            out->bootargs = (const char *)(fdt + pos);
            out->bootargs_len = plen;
          } else if (db_streq(pname, "linux,initrd-start")) {
            if (plen == 4u) out->initrd_start = db_rd32_be(fdt + pos);
            else if (plen == 8u) out->initrd_start = db_rd64_be(fdt + pos);
          } else if (db_streq(pname, "linux,initrd-end")) {
            if (plen == 4u) out->initrd_end = db_rd32_be(fdt + pos);
            else if (plen == 8u) out->initrd_end = db_rd64_be(fdt + pos);
          }
        }
      }
      pos = (pos + plen + 3u) & ~3u;
    } else if (tok == DB_FDT_NOP) {
      continue;
    } else if (tok == DB_FDT_END) {
      break;
    } else {
      break;
    }
  }

  /* Inspect #BOOTCONFIG\n trailer at tail of initrd when mapped in memory */
  if (inspect_initrd_mem && out->initrd_start != 0u &&
      out->initrd_end > out->initrd_start + 20u) {
    uint64_t isz = out->initrd_end - out->initrd_start;
    if (isz <= 128ULL * 1024ULL * 1024ULL) {
      const uint8_t *tail = (const uint8_t *)(uintptr_t)(out->initrd_end - 20u);
      static const char kMagic[13] = "#BOOTCONFIG\n";
      int match = 1;
      for (int i = 0; i < 12; ++i) {
        if ((char)tail[8 + i] != kMagic[i]) {
          match = 0;
          break;
        }
      }
      if (match) {
        uint32_t bc_sz = db_rd32_le(tail + 0);
        if (bc_sz > 0u && bc_sz <= 65536u && (uint64_t)bc_sz + 20u <= isz) {
          out->bootconfig = (const char *)(uintptr_t)(out->initrd_end - 20u - bc_sz);
          out->bootconfig_len = bc_sz;
        }
      }
    }
  }

  /* Classify boot kind: charger > recovery > normal */
  if (db_text_has_mode(out->bootargs, out->bootargs_len, "charger") ||
      db_text_has_mode(out->bootconfig, out->bootconfig_len, "charger")) {
    out->kind = DB_KIND_CHARGER;
    return;
  }
  if (db_text_has_mode(out->bootargs, out->bootargs_len, "recovery") ||
      db_text_has_mode(out->bootconfig, out->bootconfig_len, "recovery")) {
    out->kind = DB_KIND_RECOVERY;
    return;
  }
  if (out->initrd_end > out->initrd_start) {
    uint64_t initrd_sz = out->initrd_end - out->initrd_start;
    if (initrd_sz >= DB_RECOVERY_INITRD_THRESHOLD) {
      out->kind = DB_KIND_RECOVERY;
      return;
    }
  }
}

/* ---- Strict-alignment safe LZ4 Frame Decompressor ----
 * Supports standard LZ4 Frame (0x184D2204, e.g. `lz4 -9 -B7 --no-frame-checksum`).
 * Returns 0 on success with *out_written set, negative error code on failure. */

static inline int db_lz4_decode_block(const uint8_t *src, size_t src_len,
                                      uint8_t *dst, size_t dst_cap,
                                      size_t *out_written) {
  const uint8_t *ip = src;
  const uint8_t *iend = src + src_len;
  uint8_t *op = dst;
  uint8_t *oend = dst + dst_cap;

  while (ip < iend) {
    uint8_t token = *ip++;
    size_t lit_len = (size_t)(token >> 4);
    if (lit_len == 15u) {
      uint8_t s;
      do {
        if (ip >= iend) return -11;
        s = *ip++;
        lit_len += s;
      } while (s == 255u);
    }
    if (lit_len > (size_t)(iend - ip) || lit_len > (size_t)(oend - op)) {
      return -12;
    }
    /* Fast 8-byte aligned literal copy when both pointers are 8-byte aligned */
    if (lit_len >= 16u && ((((uintptr_t)ip ^ (uintptr_t)op) & 7u) == 0u)) {
      while (lit_len > 0u && (((uintptr_t)op & 7u) != 0u)) {
        *op++ = *ip++;
        --lit_len;
      }
      while (lit_len >= 8u) {
        *(uint64_t *)op = *(const uint64_t *)ip;
        op += 8;
        ip += 8;
        lit_len -= 8;
      }
    }
    while (lit_len--) {
      *op++ = *ip++;
    }
    if (ip >= iend) break; /* Last sequence has literals only */

    if ((size_t)(iend - ip) < 2u) return -13;
    uint16_t offset = db_rd16_le(ip);
    ip += 2;
    if (offset == 0u || (size_t)(op - dst) < (size_t)offset) return -14;

    size_t match_len = (size_t)(token & 0x0Fu) + 4u;
    if ((token & 0x0Fu) == 15u) {
      uint8_t s;
      do {
        if (ip >= iend) return -15;
        s = *ip++;
        match_len += s;
      } while (s == 255u);
    }
    if (match_len > (size_t)(oend - op)) return -16;

    const uint8_t *ref = op - offset;
    if (offset >= 8u && match_len >= 16u &&
        ((((uintptr_t)ref ^ (uintptr_t)op) & 7u) == 0u)) {
      while (match_len > 0u && (((uintptr_t)op & 7u) != 0u)) {
        *op++ = *ref++;
        --match_len;
      }
      while (match_len >= 8u) {
        *(uint64_t *)op = *(const uint64_t *)ref;
        op += 8;
        ref += 8;
        match_len -= 8;
      }
    }
    while (match_len--) {
      *op++ = *ref++;
    }
  }

  *out_written = (size_t)(op - dst);
  return 0;
}

static inline int db_lz4_frame_decompress(const uint8_t *src, size_t src_len,
                                          uint8_t *dst, size_t dst_cap,
                                          size_t *out_written) {
  if (!src || !dst || !out_written || src_len < 11u) return -1;
  uint32_t magic = db_rd32_le(src);
  if (magic != 0x184D2204u) return -2;

  uint8_t flg = src[4];
  if ((flg >> 6) != 1u) return -3; /* Version must be 01 */
  int block_indep = (flg >> 5) & 1;
  int block_csum  = (flg >> 4) & 1;
  int content_sz  = (flg >> 3) & 1;
  int content_cs  = (flg >> 2) & 1;
  int dict_id     = flg & 1;
  if (!block_indep || dict_id) return -4;

  size_t pos = 6u; /* magic(4) + FLG(1) + BD(1) */
  if (content_sz) pos += 8u;
  pos += 1u; /* HC byte */
  if (pos > src_len) return -5;

  size_t total_out = 0;
  while (pos + 4u <= src_len) {
    uint32_t bsz_raw = db_rd32_le(src + pos);
    pos += 4u;
    if (bsz_raw == 0u) {
      /* EndMark */
      if (content_cs) {
        if (pos + 4u > src_len) return -6;
        pos += 4u;
      }
      *out_written = total_out;
      return 0;
    }
    int is_uncomp = (bsz_raw & 0x80000000u) != 0u;
    uint32_t bsz = bsz_raw & 0x7FFFFFFFu;
    if (bsz > src_len - pos) return -7;
    if (is_uncomp) {
      if (bsz > dst_cap - total_out) return -8;
      for (uint32_t i = 0; i < bsz; ++i) {
        dst[total_out + i] = src[pos + i];
      }
      total_out += bsz;
    } else {
      size_t blk_out = 0;
      int rc = db_lz4_decode_block(src + pos, bsz, dst + total_out,
                                   dst_cap - total_out, &blk_out);
      if (rc != 0) return rc;
      total_out += blk_out;
    }
    pos += bsz;
    if (block_csum) {
      if (pos + 4u > src_len) return -9;
      pos += 4u;
    }
  }
  return -10; /* Truncated: missing EndMark */
}

/* ---- TB321FU SPMI Hardware Keys (verified from live.dts) ---- */

enum {
  DB_SK_VERSION_V7_MIN  = 0x70000000u,
  DB_SK_VERSION_V8_MIN  = 0x80000000u,
  DB_SK_FEATURES        = 0x04u,
  DB_SK_FEATURES_MASK   = 0x7FFu,
  DB_SK_APID_MAP        = 0x2000u,
  DB_SK_OBS_EE_STRIDE   = 0x8000u,
  DB_SK_OBS_APID_STRIDE = 0x20u,
  DB_SK_CMD             = 0x00u,
  DB_SK_STATUS          = 0x08u,
  DB_SK_RDATA0          = 0x18u,
  DB_SK_OP_EXT_READL    = 1u,
  DB_SK_STATUS_DONE     = 1u << 0,
  DB_SK_STATUS_ERRORS   = 0xEu,
  DB_SK_POLLS           = 100000u,
  DB_SK_PPID_PON        = 0x013u, /* SID 0, PID 0x13: pwrkey(bit7) + resin/voldown(bit6) */
  DB_SK_PPID_GPIO6      = 0x18Du, /* PM8550 SID 1, GPIO6: volup(bit0, active-low) */
  DB_SK_REG_RT_STS      = 0x10u,
  DB_SK_PON_RESIN       = 1u << 6,
  DB_SK_PON_KPDPWR      = 1u << 7,
  DB_KEY_POWER          = 1u << 0,
  DB_KEY_VOLDOWN        = 1u << 1,
  DB_KEY_VOLUP          = 1u << 2
};

struct db_spmi {
  volatile uint32_t *core;
  volatile uint32_t *obs;
  uint8_t ee;
  int pon_apid;
  int volup_apid;
};

static inline int db_spmi_find_apid(const struct db_spmi *s, uint32_t ppid, int *apid) {
  uint32_t ver = s->core[0];
  uint32_t apids = s->core[DB_SK_FEATURES / 4u] & DB_SK_FEATURES_MASK;
  *apid = -1;
  if (ver < DB_SK_VERSION_V7_MIN || ver >= DB_SK_VERSION_V8_MIN) return 1;
  if (apids == 0u || apids > 1024u) return 2;
  for (uint32_t i = 0; i < apids; ++i) {
    uint32_t entry = s->core[(DB_SK_APID_MAP + 4u * i) / 4u];
    if (entry && (((entry >> 8) & 0xFFFu) == ppid)) {
      *apid = (int)i;
      return 0;
    }
  }
  return 3;
}

static inline int db_spmi_read8(const struct db_spmi *s, int apid, uint8_t reg, uint8_t *val) {
  volatile uint32_t *ch = s->obs + (DB_SK_OBS_EE_STRIDE * s->ee +
                                    DB_SK_OBS_APID_STRIDE * (uint32_t)apid) / 4u;
  ch[DB_SK_CMD / 4u] = ((uint32_t)DB_SK_OP_EXT_READL << 27) | ((uint32_t)reg << 4);
  for (uint32_t n = 0; n < DB_SK_POLLS; ++n) {
    uint32_t st = ch[DB_SK_STATUS / 4u];
    if (st & DB_SK_STATUS_DONE) {
      if (st & DB_SK_STATUS_ERRORS) return 2;
      *val = (uint8_t)ch[DB_SK_RDATA0 / 4u];
      return 0;
    }
  }
  return 1;
}

static inline int db_spmi_init(struct db_spmi *s, volatile uint32_t *core,
                               volatile uint32_t *obs, uint8_t ee) {
  s->core = core;
  s->obs = obs;
  s->ee = ee;
  s->pon_apid = -1;
  s->volup_apid = -1;
  if (db_spmi_find_apid(s, DB_SK_PPID_PON, &s->pon_apid) != 0) return -1;
  if (db_spmi_find_apid(s, DB_SK_PPID_GPIO6, &s->volup_apid) != 0) {
    s->volup_apid = -1; /* Power + VolDown still work */
  }
  return 0;
}

static inline int db_spmi_sample(const struct db_spmi *s, uint8_t *pressed) {
  uint8_t v = 0;
  *pressed = 0;
  if (s->pon_apid < 0) return -1;
  if (db_spmi_read8(s, s->pon_apid, DB_SK_REG_RT_STS, &v) != 0) return -2;
  if (v & DB_SK_PON_KPDPWR) *pressed |= DB_KEY_POWER;
  if (v & DB_SK_PON_RESIN)  *pressed |= DB_KEY_VOLDOWN;
  if (s->volup_apid >= 0) {
    if (db_spmi_read8(s, s->volup_apid, DB_SK_REG_RT_STS, &v) != 0) {
      *pressed = 0;
      return -3;
    }
    if ((v & 1u) == 0u) *pressed |= DB_KEY_VOLUP; /* active low */
  }
  return 0;
}

/* ---- Interactive Dual-Boot Menu State Machine ---- */

struct db_menu_state {
  uint32_t selected_os;
  uint64_t deadline_ms;
  uint8_t last_raw;
  uint8_t stable;
  int power_seen_released; /* Prevents power-on hold from instant-skipping menu */
  int confirmed;
  int dirty;
};

static inline void db_menu_init(struct db_menu_state *st, uint32_t default_os,
                                uint64_t now_ms, uint32_t timeout_ms,
                                uint8_t initial_keys) {
  st->selected_os = (default_os == DB_OS_ANDROID) ? DB_OS_ANDROID : DB_OS_MACOS;
  st->deadline_ms = now_ms + (uint64_t)timeout_ms;
  st->last_raw = initial_keys;
  st->stable = initial_keys;
  st->power_seen_released = ((initial_keys & DB_KEY_POWER) == 0u) ? 1 : 0;
  st->confirmed = 0;
  st->dirty = 1;
}

/* Advances menu state with one debounced sample at now_ms.
 * Returns 1 when selection is finalized (either Power press or timeout), 0 to keep waiting. */
static inline int db_menu_step(struct db_menu_state *st, uint64_t now_ms, uint8_t raw_keys) {
  uint8_t rising = 0;
  if (raw_keys == st->last_raw) {
    rising = (uint8_t)(raw_keys & (uint8_t)(~st->stable));
    st->stable = raw_keys;
    if ((st->stable & DB_KEY_POWER) == 0u) {
      st->power_seen_released = 1;
    }
  }
  st->last_raw = raw_keys;

  if (rising & (DB_KEY_VOLUP | DB_KEY_VOLDOWN)) {
    st->selected_os ^= 1u;
    st->deadline_ms = now_ms + 5000ULL; /* Give comfortable 5s after manual toggle */
    st->dirty = 1;
    return 0;
  }
  if ((rising & DB_KEY_POWER) && st->power_seen_released) {
    st->confirmed = 1;
    st->dirty = 1;
    return 1;
  }
  if (now_ms >= st->deadline_ms) {
    st->confirmed = 1;
    return 1;
  }
  return 0;
}

#endif /* TB321FU_DUALBOOT_CORE_H_ */
