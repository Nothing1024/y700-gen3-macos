// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding ARM64 pre-kernel stub for TB321FU pure-RAM offline GPT switch/rollback:
//   1) Appends embedded recovery LZ4 initrd overlay right before Android's #BOOTCONFIG\n trailer
//      and updates FDT /chosen/linux,initrd-{start,end}.
//   2) Patches exact 10-byte "init=/init" -> "rdinit=/ux" in FDT /chosen/bootargs so Linux runs
//      our clean PID 1 shim /ux (bypassing magiskinit in init_boot_<slot>) -> stock /system/bin/init.
#include <stdint.h>
#include <stddef.h>

struct StubParams {
    uint64_t stock_entry_delta; // signed byte offset from _stub_start to original kernel entry
    uint64_t overlay_offset;    // byte offset from _stub_start to embedded ramdisk.lz4
    uint64_t overlay_size;      // exact byte length of embedded ramdisk.lz4
    uint64_t dst_initrd_base;   // clean RAM address (0xB0000000) for combined initrd
};

__attribute__((section(".params"), used))
volatile struct StubParams g_params = { 0, 0, 0, 0xB0000000ULL };

static uint32_t be32(const volatile uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t be64(const volatile uint8_t *p) {
    return ((uint64_t)be32(p) << 32) | be32(p + 4);
}
static void put_be64(volatile uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v >> 56); p[1] = (uint8_t)(v >> 48);
    p[2] = (uint8_t)(v >> 40); p[3] = (uint8_t)(v >> 32);
    p[4] = (uint8_t)(v >> 24); p[5] = (uint8_t)(v >> 16);
    p[6] = (uint8_t)(v >> 8);  p[7] = (uint8_t)(v);
}
static uint32_t le32(const volatile uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int streq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}
static void copy_bytes(uint8_t *dst, const uint8_t *src, uint64_t n) {
    while (n >= 8 && (((uintptr_t)dst | (uintptr_t)src) & 7) == 0) {
        *(uint64_t *)dst = *(const uint64_t *)src;
        dst += 8; src += 8; n -= 8;
    }
    while (n--) *dst++ = *src++;
}
static void clean_dcache(uintptr_t start, uint64_t len) {
    uintptr_t p = start & ~63ULL;
    uintptr_t end = start + len;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64;
    }
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
}

void stub_main(uint64_t fdt_addr, uint64_t stub_addr) {
    uint8_t *fdt = (uint8_t *)(uintptr_t)fdt_addr;
    if (!fdt || be32(fdt) != 0xd00dfeedU) return;
    uint32_t totalsize = be32(fdt + 4);
    uint32_t off_struct = be32(fdt + 8);
    uint32_t off_strings = be32(fdt + 12);
    uint32_t size_struct = be32(fdt + 36);
    if (off_struct + size_struct > totalsize || off_strings >= totalsize) return;

    uint8_t *p = fdt + off_struct;
    uint8_t *end = p + size_struct;
    int depth = 0, in_chosen = 0;
    uint8_t *p_start = 0, *p_end = 0, *p_args = 0;
    uint32_t l_start = 0, l_end = 0, l_args = 0;

    while (p + 4 <= end) {
        uint32_t tag = be32(p);
        p += 4;
        if (tag == 1) { // FDT_BEGIN_NODE
            const char *name = (const char *)p;
            if (depth == 1 && streq(name, "chosen")) in_chosen = 1;
            depth++;
            while (p < end && *p) p++;
            p = (uint8_t *)(((uintptr_t)p + 4) & ~3ULL);
        } else if (tag == 2) { // FDT_END_NODE
            depth--;
            if (depth == 1) in_chosen = 0;
        } else if (tag == 3) { // FDT_PROP
            if (p + 8 > end) break;
            uint32_t plen = be32(p);
            uint32_t nameoff = be32(p + 4);
            p += 8;
            if (p + plen > end) break;
            if (in_chosen && depth == 2 && off_strings + nameoff < totalsize) {
                const char *pname = (const char *)(fdt + off_strings + nameoff);
                if (streq(pname, "linux,initrd-start")) { p_start = p; l_start = plen; }
                else if (streq(pname, "linux,initrd-end")) { p_end = p; l_end = plen; }
                else if (streq(pname, "bootargs")) { p_args = p; l_args = plen; }
            }
            p += (plen + 3) & ~3U;
        } else if (tag == 4) {
            continue;
        } else {
            break;
        }
    }

    if (!p_start || !p_end || l_start != 8 || l_end != 8) return;
    uint64_t old_start = be64(p_start);
    uint64_t old_end = be64(p_end);
    if (old_end <= old_start || old_end - old_start > 0x04000000ULL) return;
    uint64_t old_len = old_end - old_start;

    // Detect Android #BOOTCONFIG\n trailer (last 12 bytes = "#BOOTCONFIG\n", -16 = csum, -20 = size)
    static const char bc_magic[13] = "#BOOTCONFIG\n";
    uint64_t bc_total = 0;
    if (old_len >= 20) {
        const uint8_t *tail = (const uint8_t *)(uintptr_t)(old_end - 12);
        int match = 1;
        for (int i = 0; i < 12; ++i) if ((char)tail[i] != bc_magic[i]) match = 0;
        if (match) {
            uint32_t bc_size = le32((const uint8_t *)(uintptr_t)(old_end - 20));
            if (bc_size <= old_len - 20) {
                bc_total = (uint64_t)bc_size + 20ULL;
            }
        }
    }

    uint64_t cpio_len = old_len - bc_total;
    uint8_t *dst = (uint8_t *)(uintptr_t)g_params.dst_initrd_base;
    uint64_t pos = 0;

    copy_bytes(dst + pos, (const uint8_t *)(uintptr_t)old_start, cpio_len);
    pos += cpio_len;
    while (pos & 7) dst[pos++] = 0;

    const uint8_t *overlay = (const uint8_t *)(uintptr_t)(stub_addr + g_params.overlay_offset);
    copy_bytes(dst + pos, overlay, g_params.overlay_size);
    pos += g_params.overlay_size;
    while (pos & 7) dst[pos++] = 0;

    if (bc_total > 0) {
        copy_bytes(dst + pos, (const uint8_t *)(uintptr_t)(old_end - bc_total), bc_total);
        pos += bc_total;
    }

    uint64_t new_start = g_params.dst_initrd_base;
    uint64_t new_end = new_start + pos;
    put_be64(p_start, new_start);
    put_be64(p_end, new_end);

    // Patch exact 10-byte "init=/init" -> "rdinit=/ux" in /chosen/bootargs
    if (p_args && l_args >= 11) {
        static const char find_s[11] = "init=/init";
        static const char repl_s[11] = "rdinit=/ux";
        for (uint32_t i = 0; i + 10 < l_args; ++i) {
            int ok = 1;
            for (uint32_t j = 0; j < 10; ++j) {
                if ((char)p_args[i + j] != find_s[j]) { ok = 0; break; }
            }
            if (ok && (i == 0 || p_args[i - 1] == ' ') &&
                (p_args[i + 10] == ' ' || p_args[i + 10] == '\0')) {
                for (uint32_t j = 0; j < 10; ++j) p_args[i + j] = (uint8_t)repl_s[j];
                clean_dcache((uintptr_t)(p_args + i), 16);
                break;
            }
        }
    }

    clean_dcache((uintptr_t)dst, pos);
    clean_dcache((uintptr_t)p_start, 8);
    clean_dcache((uintptr_t)p_end, 8);
}
