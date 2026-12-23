// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room Mach-O LC_BUILD_VERSION PLATFORM_IOS -> PLATFORM_MACCATALYST rewriter with strict FairPlay DRM refusal.
// Zero external dependencies; compiles identically as 4 KiB arm64e binary and host ASan+UBSan test.
#pragma once
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <libkern/OSByteOrder.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TB_IPA_OK = 0,
    TB_IPA_NOT_MACHO = 1,
    TB_IPA_ERR_ENCRYPTED_FAIRPLAY = -1,
    TB_IPA_ERR_TRUNCATED = -2,
    TB_IPA_ERR_NO_ARM64 = -3,
    TB_IPA_ERR_UNSUPPORTED_LC = -4,
} TbIpaPatchResult;

typedef struct {
    unsigned slices_seen;
    unsigned slices_patched;
    unsigned encrypted_slices;
    uint32_t orig_platform;
    uint32_t new_platform;
} TbIpaPatchReport;

static inline TbIpaPatchResult tb_ipa_check_slice_fairplay(const uint8_t *slice, size_t len, TbIpaPatchReport *rep) {
    if (len < sizeof(struct mach_header_64)) return TB_IPA_ERR_TRUNCATED;
    struct mach_header_64 hdr;
    memcpy(&hdr, slice, sizeof(hdr));
    if (hdr.magic != MH_MAGIC_64 || hdr.cputype != CPU_TYPE_ARM64) return TB_IPA_NOT_MACHO;

    const size_t cmdEnd = sizeof(hdr) + (size_t)hdr.sizeofcmds;
    if (cmdEnd < sizeof(hdr) || cmdEnd > len) return TB_IPA_ERR_TRUNCATED;

    size_t off = sizeof(hdr);
    for (uint32_t i = 0; i < hdr.ncmds; ++i) {
        if (off + sizeof(struct load_command) > cmdEnd) return TB_IPA_ERR_TRUNCATED;
        struct load_command lc;
        memcpy(&lc, slice + off, sizeof(lc));
        if (lc.cmdsize < sizeof(struct load_command) || off + lc.cmdsize > cmdEnd) {
            return TB_IPA_ERR_TRUNCATED;
        }
        // HARD FAIRPLAY DRM GUARD: refuse encrypted App Store binaries (cryptid != 0) or truncated encryption commands.
        if (lc.cmd == LC_ENCRYPTION_INFO_64) {
            if (lc.cmdsize < sizeof(struct encryption_info_command_64)) return TB_IPA_ERR_TRUNCATED;
            struct encryption_info_command_64 enc;
            memcpy(&enc, slice + off, sizeof(enc));
            if (enc.cryptid != 0u) {
                if (rep) rep->encrypted_slices += 1u;
                return TB_IPA_ERR_ENCRYPTED_FAIRPLAY;
            }
        } else if (lc.cmd == LC_ENCRYPTION_INFO) {
            if (lc.cmdsize < sizeof(struct encryption_info_command)) return TB_IPA_ERR_TRUNCATED;
            struct encryption_info_command enc;
            memcpy(&enc, slice + off, sizeof(enc));
            if (enc.cryptid != 0u) {
                if (rep) rep->encrypted_slices += 1u;
                return TB_IPA_ERR_ENCRYPTED_FAIRPLAY;
            }
        }
        off += lc.cmdsize;
    }
    return TB_IPA_OK;
}

static inline TbIpaPatchResult tb_ipa_patch_macho_slice(uint8_t *slice, size_t len, TbIpaPatchReport *rep) {
    TbIpaPatchResult chk = tb_ipa_check_slice_fairplay(slice, len, rep);
    if (chk != TB_IPA_OK) return chk;

    struct mach_header_64 hdr;
    memcpy(&hdr, slice, sizeof(hdr));
    const size_t cmdEnd = sizeof(hdr) + (size_t)hdr.sizeofcmds;

    size_t off = sizeof(hdr);
    bool patched = false;
    for (uint32_t i = 0; i < hdr.ncmds; ++i) {
        struct load_command lc;
        memcpy(&lc, slice + off, sizeof(lc));
        if (lc.cmd == LC_BUILD_VERSION && lc.cmdsize >= sizeof(struct build_version_command)) {
            struct build_version_command bv;
            memcpy(&bv, slice + off, sizeof(bv));
            if (rep && rep->orig_platform == 0u) rep->orig_platform = bv.platform;
            if (bv.platform == PLATFORM_IOS || bv.platform == PLATFORM_IOSSIMULATOR) {
                bv.platform = PLATFORM_MACCATALYST;
                if (bv.minos < 0x000e0000u) bv.minos = 0x000e0000u;
                if (bv.sdk < 0x000e0000u) bv.sdk = 0x000e0000u;
                memcpy(slice + off, &bv, sizeof(bv));
                patched = true;
                if (rep) rep->new_platform = bv.platform;
            } else if (bv.platform == PLATFORM_MACCATALYST) {
                if (rep) rep->new_platform = bv.platform;
            }
        }
        off += lc.cmdsize;
        if (off > cmdEnd) return TB_IPA_ERR_TRUNCATED;
    }

    if (rep) {
        rep->slices_seen += 1u;
        if (patched) rep->slices_patched += 1u;
    }
    return TB_IPA_OK;
}

static inline TbIpaPatchResult tb_ipa_patch_macho_buffer(uint8_t *buf, size_t len, TbIpaPatchReport *rep) {
    if (rep) memset(rep, 0, sizeof(*rep));
    if (!buf || len < 4u) return TB_IPA_NOT_MACHO;

    uint32_t magic = 0;
    memcpy(&magic, buf, sizeof(magic));
    if (magic == MH_MAGIC_64) {
        return tb_ipa_patch_macho_slice(buf, len, rep);
    }
    if (magic == FAT_MAGIC || magic == FAT_CIGAM) {
        if (len < sizeof(struct fat_header)) return TB_IPA_ERR_TRUNCATED;
        struct fat_header fh;
        memcpy(&fh, buf, sizeof(fh));
        const uint32_t nfat = (magic == FAT_CIGAM) ? OSSwapInt32(fh.nfat_arch) : fh.nfat_arch;
        if (nfat == 0u || nfat > 16u) return TB_IPA_ERR_TRUNCATED;
        const size_t hdrEnd = sizeof(fh) + (size_t)nfat * sizeof(struct fat_arch);
        if (hdrEnd > len) return TB_IPA_ERR_TRUNCATED;
        bool sawArm64 = false;
        // Pass 1: validate bounds and FairPlay status of ALL arm64 slices BEFORE mutating any slice.
        for (uint32_t i = 0; i < nfat; ++i) {
            struct fat_arch fa;
            memcpy(&fa, buf + sizeof(fh) + (size_t)i * sizeof(fa), sizeof(fa));
            const uint32_t cputype = (magic == FAT_CIGAM) ? OSSwapInt32((uint32_t)fa.cputype) : (uint32_t)fa.cputype;
            const uint32_t foff = (magic == FAT_CIGAM) ? OSSwapInt32(fa.offset) : fa.offset;
            const uint32_t fsize = (magic == FAT_CIGAM) ? OSSwapInt32(fa.size) : fa.size;
            if ((size_t)foff < hdrEnd || (size_t)foff > len || (size_t)fsize > len - (size_t)foff) {
                return TB_IPA_ERR_TRUNCATED;
            }
            if ((cpu_type_t)cputype != CPU_TYPE_ARM64) continue;
            sawArm64 = true;
            TbIpaPatchResult chk = tb_ipa_check_slice_fairplay(buf + foff, fsize, rep);
            if (chk < 0) return chk;
        }
        if (!sawArm64) return TB_IPA_ERR_NO_ARM64;
        // Pass 2: mutate validated arm64 slices.
        for (uint32_t i = 0; i < nfat; ++i) {
            struct fat_arch fa;
            memcpy(&fa, buf + sizeof(fh) + (size_t)i * sizeof(fa), sizeof(fa));
            const uint32_t cputype = (magic == FAT_CIGAM) ? OSSwapInt32((uint32_t)fa.cputype) : (uint32_t)fa.cputype;
            const uint32_t foff = (magic == FAT_CIGAM) ? OSSwapInt32(fa.offset) : fa.offset;
            const uint32_t fsize = (magic == FAT_CIGAM) ? OSSwapInt32(fa.size) : fa.size;
            if ((cpu_type_t)cputype != CPU_TYPE_ARM64) continue;
            TbIpaPatchResult r = tb_ipa_patch_macho_slice(buf + foff, fsize, rep);
            if (r < 0) return r;
        }
        return TB_IPA_OK;
    }
    return TB_IPA_NOT_MACHO;
}

#ifdef __cplusplus
}
#endif
