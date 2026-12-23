// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU Single-Partition boot_b Dual-Boot Switcher (Bare-Metal ARM64)
// Renders a crisp 3s interactive OS picker on Display_Reserved (0xD5100000),
// reads TB321FU SPMI Power/Vol+/Vol- keys, preserves stock Recovery & Charger
// modes natively, and launches either macOS 27.3 or CRC32-verified Stock Android 16.

#include "dualboot_core.h"
#include "font8x16.h"

#define FB_BASE   0xD5100000ULL
#define FB_WIDTH  1600u
#define FB_HEIGHT 2560u

#define SPMI_CORE_PA   0x0C400000ULL
#define SPMI_OBSRVR_PA 0x0C440000ULL
#define SPMI_EE        0u

#define COL_BG         0x0010141Cu
#define COL_BORDER     0x002B3548u
#define COL_HEADER_BG  0x0018202Eu
#define COL_CARD_IDLE  0x00161C27u
#define COL_MAC_SEL    0x001D4ED8u
#define COL_MAC_ACCENT 0x0060A5FAu
#define COL_AND_SEL    0x0015803Du
#define COL_AND_ACCENT 0x004ADE80u
#define COL_TEXT_HI    0x00F8FAFCu
#define COL_TEXT_DIM   0x0094A3B8u
#define COL_BAR_TRACK  0x001E293Bu
#define COL_ERR_BG     0x007F1D1Du
#define COL_ERR_ACCENT 0x00F87171u

extern const uint8_t trampoline_copy_and_boot[] __attribute__((visibility("hidden")));
extern const uint8_t trampoline_copy_and_boot_end[] __attribute__((visibility("hidden")));

typedef void (*tramp_fn)(uint64_t dst, uint64_t src, uint64_t len16, uint64_t fdt_pa);

/* Minimal strict-alignment-safe libc fallbacks for -ffreestanding */
void *memcpy(void *dst, const void *src, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  const uint8_t *s = (const uint8_t *)src;
  while (n--) *d++ = *s++;
  return dst;
}

void *memset(void *dst, int c, size_t n) {
  uint8_t *d = (uint8_t *)dst;
  uint8_t v = (uint8_t)c;
  while (n--) *d++ = v;
  return dst;
}

static inline uint64_t read_cntpct(void) {
  uint64_t v;
  __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
  return v;
}

static inline uint64_t read_cntfrq(void) {
  uint64_t v;
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
  return v ? v : 19200000ULL;
}

static uint64_t now_ms(uint64_t freq) {
  uint64_t ticks_per_ms = freq / 1000ULL;
  if (ticks_per_ms == 0ULL) ticks_per_ms = 19200ULL;
  return read_cntpct() / ticks_per_ms;
}

static void delay_ms(uint64_t freq, uint64_t ms) {
  uint64_t start = now_ms(freq);
  while ((now_ms(freq) - start) < ms) {
    __asm__ volatile("yield" ::: "memory");
  }
}

static void cache_publish(uint64_t addr, uint64_t len) {
  uint64_t ctr = 0;
  __asm__ volatile("dsb sy; mrs %0, ctr_el0" : "=r"(ctr) :: "memory");
  uint64_t dline = 4ULL << ((ctr >> 16) & 0xFu);
  uint64_t p = addr & ~(dline - 1ULL);
  uint64_t end = addr + len;
  while (p < end) {
    __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    p += dline;
  }
  __asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
}

/* ---- 1600x2560 BGRA32 Continuous-Splash Framebuffer UI ---- */

static void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
  if (x >= FB_WIDTH || y >= FB_HEIGHT) return;
  if (x + w > FB_WIDTH) w = FB_WIDTH - x;
  if (y + h > FB_HEIGHT) h = FB_HEIGHT - y;
  volatile uint32_t *fb = (volatile uint32_t *)(uintptr_t)FB_BASE;
  uint64_t pair = ((uint64_t)color << 32) | (uint64_t)color;
  for (uint32_t row = y; row < y + h; ++row) {
    volatile uint32_t *p = fb + (size_t)row * FB_WIDTH + x;
    uint32_t rem = w;
    if (rem > 0u && (((uintptr_t)p & 7u) != 0u)) {
      *p++ = color;
      --rem;
    }
    volatile uint64_t *p64 = (volatile uint64_t *)p;
    while (rem >= 2u) {
      *p64++ = pair;
      rem -= 2u;
    }
    if (rem) {
      *(volatile uint32_t *)p64 = color;
    }
  }
}

static void fb_draw_char(uint32_t x, uint32_t y, char ch, uint32_t fg, uint32_t bg, uint32_t scale) {
  uint8_t c = (uint8_t)ch;
  if (c < 0x20u || c > 0x7Eu) c = '?';
  const uint8_t *glyph = kFont8x8[c - 0x20u];
  for (uint32_t gy = 0; gy < 8u; ++gy) {
    uint8_t bits = glyph[gy];
    for (uint32_t gx = 0; gx < 8u; ++gx) {
      uint32_t col = ((bits >> gx) & 1u) ? fg : bg;
      fb_fill_rect(x + gx * scale, y + gy * scale, scale, scale, col);
    }
  }
}

static void fb_draw_str(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg, uint32_t scale) {
  uint32_t cx = x;
  uint32_t step = 8u * scale;
  while (*s) {
    fb_draw_char(cx, y, *s++, fg, bg, scale);
    cx += step;
  }
}

static void fb_draw_u32_hex(uint32_t x, uint32_t y, uint32_t val, uint32_t fg, uint32_t bg, uint32_t scale) {
  char buf[11];
  buf[0] = '0';
  buf[1] = 'x';
  for (int i = 0; i < 8; ++i) {
    uint32_t nib = (val >> (28 - i * 4)) & 0xFu;
    buf[2 + i] = (char)(nib < 10u ? ('0' + nib) : ('A' + nib - 10u));
  }
  buf[10] = '\0';
  fb_draw_str(x, y, buf, fg, bg, scale);
}

static void fb_sync(void) {
  __asm__ volatile("dsb sy" ::: "memory");
}

/* Menu card coordinates (lower section, keeping top Lenovo splash visible) */
#define CARD_X 100u
#define CARD_Y 1640u
#define CARD_W 1400u
#define CARD_H 760u

static void draw_menu_full(uint32_t selected, uint32_t rem_sec, uint32_t bar_pct, const char *status_line) {
  /* Outer border + card body */
  fb_fill_rect(CARD_X - 4u, CARD_Y - 4u, CARD_W + 8u, CARD_H + 8u, COL_BORDER);
  fb_fill_rect(CARD_X, CARD_Y, CARD_W, CARD_H, COL_BG);

  /* Header strip */
  fb_fill_rect(CARD_X, CARD_Y, CARD_W, 100u, COL_HEADER_BG);
  fb_fill_rect(CARD_X, CARD_Y + 96u, CARD_W, 4u, COL_MAC_ACCENT);
  fb_draw_str(CARD_X + 48u, CARD_Y + 34u, "LEGION Y700 GEN 3  |  DUAL BOOT", COL_TEXT_HI, COL_HEADER_BG, 4u);

  /* Option 0: macOS 27.3 */
  uint32_t mac_bg = (selected == DB_OS_MACOS) ? COL_MAC_SEL : COL_CARD_IDLE;
  uint32_t mac_fg = (selected == DB_OS_MACOS) ? COL_TEXT_HI : COL_TEXT_DIM;
  fb_fill_rect(CARD_X + 40u, CARD_Y + 140u, CARD_W - 80u, 150u, mac_bg);
  if (selected == DB_OS_MACOS) {
    fb_fill_rect(CARD_X + 40u, CARD_Y + 140u, 16u, 150u, COL_MAC_ACCENT);
  }
  fb_draw_str(CARD_X + 88u, CARD_Y + 174u,
              (selected == DB_OS_MACOS) ? "> macOS 27.3  (NativeMetal V2)" : "  macOS 27.3  (NativeMetal V2)",
              mac_fg, mac_bg, 4u);
  fb_draw_str(CARD_X + 152u, CARD_Y + 232u, "sda17 150 GiB  |  130 GiB APFS Data",
              (selected == DB_OS_MACOS) ? COL_TEXT_HI : COL_TEXT_DIM, mac_bg, 3u);

  /* Option 1: Android 16 */
  uint32_t and_bg = (selected == DB_OS_ANDROID) ? COL_AND_SEL : COL_CARD_IDLE;
  uint32_t and_fg = (selected == DB_OS_ANDROID) ? COL_TEXT_HI : COL_TEXT_DIM;
  fb_fill_rect(CARD_X + 40u, CARD_Y + 320u, CARD_W - 80u, 150u, and_bg);
  if (selected == DB_OS_ANDROID) {
    fb_fill_rect(CARD_X + 40u, CARD_Y + 320u, 16u, 150u, COL_AND_ACCENT);
  }
  fb_draw_str(CARD_X + 88u, CARD_Y + 354u,
              (selected == DB_OS_ANDROID) ? "> Android 16  (ZUXOS + Magisk)" : "  Android 16  (ZUXOS + Magisk)",
              and_fg, and_bg, 4u);
  fb_draw_str(CARD_X + 152u, CARD_Y + 412u, "sda16 307 GiB  |  Stock Kernel + Recovery",
              (selected == DB_OS_ANDROID) ? COL_TEXT_HI : COL_TEXT_DIM, and_bg, 3u);

  /* Hint line */
  fb_draw_str(CARD_X + 48u, CARD_Y + 516u, "Vol+/Vol-: Switch OS     Power: Boot Now", COL_TEXT_DIM, COL_BG, 3u);

  /* Countdown + Progress bar */
  fb_fill_rect(CARD_X + 40u, CARD_Y + 576u, CARD_W - 80u, 28u, COL_BAR_TRACK);
  uint32_t fill_w = ((CARD_W - 80u) * bar_pct) / 100u;
  uint32_t bar_col = (selected == DB_OS_MACOS) ? COL_MAC_ACCENT : COL_AND_ACCENT;
  if (fill_w > 0u) {
    fb_fill_rect(CARD_X + 40u, CARD_Y + 576u, fill_w, 28u, bar_col);
  }

  fb_fill_rect(CARD_X + 40u, CARD_Y + 632u, CARD_W - 80u, 64u, COL_BG);
  if (status_line) {
    fb_draw_str(CARD_X + 48u, CARD_Y + 644u, status_line, COL_TEXT_HI, COL_BG, 4u);
  } else {
    char msg[48];
    const char *prefix = (selected == DB_OS_MACOS) ? "Auto-booting macOS 27.3 in " : "Auto-booting Android 16 in ";
    uint32_t idx = 0;
    while (prefix[idx]) { msg[idx] = prefix[idx]; ++idx; }
    msg[idx++] = (char)('0' + (rem_sec > 9u ? 9u : rem_sec));
    msg[idx++] = 's';
    msg[idx++] = '.';
    msg[idx++] = '.';
    msg[idx++] = '.';
    msg[idx] = '\0';
    fb_draw_str(CARD_X + 48u, CARD_Y + 644u, msg, COL_TEXT_HI, COL_BG, 4u);
  }
  fb_sync();
}

static void draw_status_only(uint32_t selected, uint32_t rem_sec, uint32_t bar_pct, const char *status_line) {
  fb_fill_rect(CARD_X + 40u, CARD_Y + 576u, CARD_W - 80u, 28u, COL_BAR_TRACK);
  uint32_t fill_w = ((CARD_W - 80u) * bar_pct) / 100u;
  uint32_t bar_col = (selected == DB_OS_MACOS) ? COL_MAC_ACCENT : COL_AND_ACCENT;
  if (fill_w > 0u) {
    fb_fill_rect(CARD_X + 40u, CARD_Y + 576u, fill_w, 28u, bar_col);
  }
  fb_fill_rect(CARD_X + 40u, CARD_Y + 632u, CARD_W - 80u, 64u, COL_BG);
  if (status_line) {
    fb_draw_str(CARD_X + 48u, CARD_Y + 644u, status_line, COL_TEXT_HI, COL_BG, 4u);
  } else {
    char msg[48];
    const char *prefix = (selected == DB_OS_MACOS) ? "Auto-booting macOS 27.3 in " : "Auto-booting Android 16 in ";
    uint32_t idx = 0;
    while (prefix[idx]) { msg[idx] = prefix[idx]; ++idx; }
    msg[idx++] = (char)('0' + (rem_sec > 9u ? 9u : rem_sec));
    msg[idx++] = 's';
    msg[idx++] = '.';
    msg[idx++] = '.';
    msg[idx++] = '.';
    msg[idx] = '\0';
    fb_draw_str(CARD_X + 48u, CARD_Y + 644u, msg, COL_TEXT_HI, COL_BG, 4u);
  }
  fb_sync();
}

static void draw_error(const char *msg, uint32_t code) {
  fb_fill_rect(CARD_X, CARD_Y + 580u, CARD_W, 180u, COL_ERR_BG);
  fb_fill_rect(CARD_X, CARD_Y + 580u, CARD_W, 8u, COL_ERR_ACCENT);
  fb_draw_str(CARD_X + 48u, CARD_Y + 616u, msg, COL_TEXT_HI, COL_ERR_BG, 4u);
  fb_draw_str(CARD_X + 48u, CARD_Y + 676u, "CODE:", COL_TEXT_HI, COL_ERR_BG, 3u);
  fb_draw_u32_hex(CARD_X + 200u, CARD_Y + 676u, code, COL_TEXT_HI, COL_ERR_BG, 3u);
  fb_sync();
}

static inline uint64_t align_up(uint64_t v, uint64_t a) {
  return (v + a - 1ULL) & ~(a - 1ULL);
}

static void launch_via_trampoline(uint64_t dst, uint64_t src, uint64_t len,
                                  uint64_t tramp_pa, uint64_t fdt_pa) {
  uint64_t len16 = align_up(len, 16ULL);
  size_t tramp_sz = (size_t)(trampoline_copy_and_boot_end - trampoline_copy_and_boot);
  uint8_t *tp = (uint8_t *)(uintptr_t)tramp_pa;
  for (size_t i = 0; i < tramp_sz; ++i) {
    tp[i] = trampoline_copy_and_boot[i];
  }
  cache_publish(tramp_pa, (uint64_t)tramp_sz);
  tramp_fn fn = (tramp_fn)(uintptr_t)tramp_pa;
  fn(dst, src, len16, fdt_pa);
}

static void boot_macos(const struct db_manifest *m, uint64_t load_base,
                       uint64_t fdt_pa, uint64_t total_end) {
  uint64_t src = load_base + m->macos_off;
  uint64_t len = m->macos_size;
  const uint8_t *p = (const uint8_t *)(uintptr_t)src;
  if (p[56] != 'A' || p[57] != 'R' || p[58] != 'M' || p[59] != 0x64u) {
    draw_error("MACOS ARM64 MAGIC ERR", db_rd32_le(p + 56));
    return;
  }
  uint64_t tramp_pa = align_up(total_end + 0x10000ULL, 0x1000ULL);
  if (fdt_pa > load_base && tramp_pa + 0x2000ULL >= fdt_pa) {
    draw_error("MACOS TRAMP OVERLAP FDT", (uint32_t)(tramp_pa >> 16));
    return;
  }
  launch_via_trampoline(load_base, src, len, tramp_pa, fdt_pa);
}

static void boot_android(const struct db_manifest *m, uint64_t load_base,
                         uint64_t fdt_pa, uint64_t total_end, int show_ui) {
  uint64_t temp_pa = align_up(total_end, 0x200000ULL);
  uint64_t raw_aligned = align_up(m->android_raw_size, 0x1000ULL);
  uint64_t tramp_pa = align_up(temp_pa + raw_aligned + 0x10000ULL, 0x1000ULL);

  if (fdt_pa > load_base && tramp_pa + 0x2000ULL >= fdt_pa) {
    draw_error("ANDROID TEMP OVERLAP FDT", (uint32_t)(tramp_pa >> 16));
    return;
  }

  if (show_ui) {
    draw_status_only(DB_OS_ANDROID, 0u, 35u, "Decompressing Android 16 kernel...");
  }

  size_t written = 0;
  int rc = db_lz4_frame_decompress(
      (const uint8_t *)(uintptr_t)(load_base + m->android_lz4_off),
      (size_t)m->android_lz4_size,
      (uint8_t *)(uintptr_t)temp_pa,
      (size_t)m->android_raw_size,
      &written);
  if (rc != 0 || written != (size_t)m->android_raw_size) {
    draw_error("ANDROID LZ4 DECODE FAIL", (uint32_t)(-rc));
    return;
  }

  if (show_ui) {
    draw_status_only(DB_OS_ANDROID, 0u, 75u, "Verifying Android 16 CRC32...");
  }

  const uint8_t *kp = (const uint8_t *)(uintptr_t)temp_pa;
  if (kp[56] != 'A' || kp[57] != 'R' || kp[58] != 'M' || kp[59] != 0x64u) {
    draw_error("ANDROID ARM64 MAGIC ERR", db_rd32_le(kp + 56));
    return;
  }
  uint32_t crc = db_crc32(kp, written);
  if (crc != m->android_crc32) {
    draw_error("ANDROID CRC32 MISMATCH", crc);
    return;
  }

  if (show_ui) {
    draw_status_only(DB_OS_ANDROID, 0u, 100u, "Booting Android 16...");
  }
  launch_via_trampoline(load_base, temp_pa, (uint64_t)written, tramp_pa, fdt_pa);
}

void dualboot_main(uint64_t fdt_pa, uint64_t load_base) {
  const struct db_manifest *m =
      (const struct db_manifest *)(uintptr_t)(load_base + DB_MANIFEST_OFFSET);

  if (!db_manifest_valid(m)) {
    draw_error("DUALBOOT MANIFEST INVALID", (uint32_t)(m->magic & 0xFFFFFFFFu));
    return;
  }

  uint64_t total_end = align_up(load_base + m->android_lz4_off + m->android_lz4_size, 0x1000ULL);

  /* Inspect ABL FDT (/chosen) + #BOOTCONFIG\n trailer to preserve stock Recovery
   * and Off-Mode Charger natively with zero menu delay. */
  struct db_fdt_info fi;
  db_inspect_fdt((const void *)(uintptr_t)fdt_pa, 1, &fi);
  if (fi.kind == DB_KIND_RECOVERY || fi.kind == DB_KIND_CHARGER) {
    boot_android(m, load_base, fdt_pa, total_end, 0);
    return;
  }

  uint32_t choice = (m->default_os == DB_OS_ANDROID) ? DB_OS_ANDROID : DB_OS_MACOS;
  uint32_t timeout_ms = m->timeout_ms;

  if ((m->flags & DB_FLAG_SKIP_MENU) == 0u && timeout_ms > 0u) {
    uint64_t freq = read_cntfrq();
    struct db_spmi spmi;
    int spmi_ok = (db_spmi_init(&spmi, (volatile uint32_t *)(uintptr_t)SPMI_CORE_PA,
                                (volatile uint32_t *)(uintptr_t)SPMI_OBSRVR_PA, SPMI_EE) == 0);
    uint8_t init_keys = 0;
    if (spmi_ok) {
      if (db_spmi_sample(&spmi, &init_keys) != 0) spmi_ok = 0;
    }

    uint64_t t0 = now_ms(freq);
    struct db_menu_state mst;
    db_menu_init(&mst, choice, t0, timeout_ms, init_keys);

    uint32_t last_sec = 99u;
    uint32_t last_pct = 999u;
    uint32_t total_window = timeout_ms;

    while (1) {
      uint64_t t = now_ms(freq);
      uint64_t rem_ms = (mst.deadline_ms > t) ? (mst.deadline_ms - t) : 0ULL;
      uint32_t rem_sec = (uint32_t)((rem_ms + 999ULL) / 1000ULL);
      uint32_t pct = (total_window > 0u) ? (uint32_t)((rem_ms * 100ULL) / total_window) : 0u;
      if (pct > 100u) pct = 100u;

      if (mst.dirty) {
        total_window = (uint32_t)(mst.deadline_ms > t ? (mst.deadline_ms - t) : timeout_ms);
        if (total_window < 1000u) total_window = 1000u;
        draw_menu_full(mst.selected_os, rem_sec, 100u, NULL);
        mst.dirty = 0;
        last_sec = rem_sec;
        last_pct = 100u;
      } else if (rem_sec != last_sec || (last_pct > pct + 4u)) {
        draw_status_only(mst.selected_os, rem_sec, pct, NULL);
        last_sec = rem_sec;
        last_pct = pct;
      }

      uint8_t keys = 0;
      if (spmi_ok) {
        if (db_spmi_sample(&spmi, &keys) != 0) {
          spmi_ok = 0;
          keys = 0;
        }
      }
      if (db_menu_step(&mst, now_ms(freq), keys)) {
        choice = mst.selected_os;
        break;
      }
      delay_ms(freq, 20ULL);
    }

    if (choice == DB_OS_MACOS) {
      draw_status_only(DB_OS_MACOS, 0u, 100u, "Booting macOS 27.3...");
    }
  }

  if (choice == DB_OS_ANDROID) {
    boot_android(m, load_base, fdt_pa, total_end, 1);
  } else {
    boot_macos(m, load_base, fdt_pa, total_end);
  }
}
