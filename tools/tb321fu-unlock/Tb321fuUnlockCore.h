// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU native AuthorizationPlugin encrypted credential vault & anti-bruteforce state machine.
// Uses standard public Apple CommonCrypto: PBKDF2-HMAC-SHA256 (150k iters) + Encrypt-then-MAC
// (AES-256-CTR + HMAC-SHA256 with constant-time timingsafe_bcmp verification) + memset_s wiping.
#pragma once
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#include <Security/SecRandom.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TB_UNLOCK_MAGIC       "TBUV0001"
#define TB_UNLOCK_VERSION     1u
#define TB_UNLOCK_PBKDF_ITER  150000u
#define TB_UNLOCK_SALT_LEN    32u
#define TB_UNLOCK_IV_LEN      16u
#define TB_UNLOCK_TAG_LEN     32u
#define TB_UNLOCK_MAX_USER    128u
#define TB_UNLOCK_MAX_PASS    256u
#define TB_UNLOCK_MAX_SECRET  64u

typedef enum {
    TB_UNLOCK_KIND_NONE = 0,
    TB_UNLOCK_KIND_PIN = 1,
    TB_UNLOCK_KIND_PATTERN = 2,
} TbUnlockKind;

typedef struct __attribute__((packed)) {
    char magic[8];
    uint32_t version;
    uint32_t kind;            // TbUnlockKind
    uint32_t iterations;
    uint32_t fail_count;
    uint64_t lockout_until;   // epoch seconds (monotonic/wall)
    uint8_t salt[TB_UNLOCK_SALT_LEN];
    uint8_t iv[TB_UNLOCK_IV_LEN];
    uint32_t ct_len;
    uint8_t tag[TB_UNLOCK_TAG_LEN];
    // Followed by ct_len bytes of ciphertext:
    //   uint16_t user_len (LE), uint16_t pass_len (LE), user[user_len], pass[pass_len]
} TbUnlockVaultHeader;

static inline void tb_unlock_wipe(void *p, size_t n) {
    if (p && n > 0) {
        (void)memset_s(p, n, 0, n);
    }
}

// Validate PIN (4..8 ASCII digits) or 3x3 Pattern (4..9 unique digits '1'..'9').
static inline bool tb_unlock_validate_secret(TbUnlockKind kind, const char *secret) {
    if (!secret) return false;
    const size_t len = strlen(secret);
    if (kind == TB_UNLOCK_KIND_PIN) {
        if (len < 4u || len > 8u) return false;
        for (size_t i = 0; i < len; ++i) {
            if (secret[i] < '0' || secret[i] > '9') return false;
        }
        return true;
    }
    if (kind == TB_UNLOCK_KIND_PATTERN) {
        if (len < 4u || len > 9u) return false;
        uint16_t seen = 0;
        for (size_t i = 0; i < len; ++i) {
            if (secret[i] < '1' || secret[i] > '9') return false;
            const uint16_t bit = (uint16_t)(1u << (unsigned)(secret[i] - '1'));
            if (seen & bit) return false;
            seen |= bit;
        }
        return true;
    }
    return false;
}

// Lockout schedule: <5 fails -> 0s, 5..7 -> 60s, 8..9 -> 300s, >=10 -> 900s.
static inline uint64_t tb_unlock_lockout_seconds(uint32_t failCount) {
    if (failCount >= 10u) return 900u;
    if (failCount >= 8u) return 300u;
    if (failCount >= 5u) return 60u;
    return 0u;
}

static inline uint64_t tb_unlock_remaining_lockout(const TbUnlockVaultHeader *hdr, uint64_t nowSec) {
    if (!hdr || hdr->lockout_until <= nowSec) return 0u;
    const uint64_t rem = hdr->lockout_until - nowSec;
    // Cap remaining lockout at 900s so backward wall-clock jumps on an RTC-less boot never cause multi-year lockouts.
    return rem > 900u ? 900u : rem;
}

static inline int tb_unlock_derive_keys(const char *secret, const uint8_t salt[TB_UNLOCK_SALT_LEN],
                                        uint32_t iterations, uint8_t encKey[32], uint8_t macKey[32]) {
    // Derive a single 32B master key (1x PBKDF2 block instead of 2x) and domain-separate enc/mac keys via HMAC-SHA256.
    uint8_t master[32];
    int rc = CCKeyDerivationPBKDF(kCCPBKDF2,
                                  secret, strlen(secret),
                                  salt, TB_UNLOCK_SALT_LEN,
                                  kCCPRFHmacAlgSHA256,
                                  iterations,
                                  master, sizeof(master));
    if (rc == kCCSuccess) {
        static const uint8_t kEncInfo[4] = {'E','N','C','1'};
        static const uint8_t kMacInfo[4] = {'M','A','C','1'};
        CCHmac(kCCHmacAlgSHA256, master, sizeof(master), kEncInfo, sizeof(kEncInfo), encKey);
        CCHmac(kCCHmacAlgSHA256, master, sizeof(master), kMacInfo, sizeof(kMacInfo), macKey);
    }
    tb_unlock_wipe(master, sizeof(master));
    return rc == kCCSuccess ? 0 : -1;
}

static inline void tb_unlock_compute_tag(const uint8_t macKey[32],
                                         const TbUnlockVaultHeader *hdr,
                                         const uint8_t *ct, uint32_t ctLen,
                                         uint8_t outTag[TB_UNLOCK_TAG_LEN]) {
    // Authenticate immutable cryptographic fields + ciphertext (fail_count/lockout_until are mutable metadata).
    CCHmacContext ctx;
    CCHmacInit(&ctx, kCCHmacAlgSHA256, macKey, 32u);
    CCHmacUpdate(&ctx, hdr->magic, sizeof(hdr->magic));
    CCHmacUpdate(&ctx, &hdr->version, sizeof(hdr->version));
    CCHmacUpdate(&ctx, &hdr->kind, sizeof(hdr->kind));
    CCHmacUpdate(&ctx, &hdr->iterations, sizeof(hdr->iterations));
    CCHmacUpdate(&ctx, hdr->salt, sizeof(hdr->salt));
    CCHmacUpdate(&ctx, hdr->iv, sizeof(hdr->iv));
    CCHmacUpdate(&ctx, &hdr->ct_len, sizeof(hdr->ct_len));
    if (ct && ctLen > 0) CCHmacUpdate(&ctx, ct, ctLen);
    CCHmacFinal(&ctx, outTag);
    tb_unlock_wipe(&ctx, sizeof(ctx));
}

static inline int tb_unlock_aes_ctr(const uint8_t key[32], const uint8_t iv[TB_UNLOCK_IV_LEN],
                                    const uint8_t *in, uint8_t *out, size_t len) {
    CCCryptorRef ref = NULL;
    CCCryptorStatus st = CCCryptorCreateWithMode(
        kCCEncrypt, kCCModeCTR, kCCAlgorithmAES, ccNoPadding,
        iv, key, 32u, NULL, 0, 0, kCCModeOptionCTR_BE, &ref);
    if (st != kCCSuccess || !ref) return -1;
    size_t moved = 0;
    st = CCCryptorUpdate(ref, in, len, out, len, &moved);
    CCCryptorRelease(ref);
    return (st == kCCSuccess && moved == len) ? 0 : -1;
}

// Seal username + password into outBuf (must be >= sizeof(TbUnlockVaultHeader) + 4 + uLen + pLen).
static inline int tb_unlock_seal(TbUnlockKind kind, const char *secret,
                                 const char *username, const char *password,
                                 uint32_t iterations,
                                 uint8_t *outBuf, size_t outCap, size_t *outLen) {
    if (!tb_unlock_validate_secret(kind, secret) || !username || !password || !outBuf || !outLen) {
        return -1;
    }
    const size_t uLen = strlen(username);
    const size_t pLen = strlen(password);
    if (uLen == 0u || uLen > TB_UNLOCK_MAX_USER || pLen == 0u || pLen > TB_UNLOCK_MAX_PASS) {
        return -2;
    }
    const uint32_t ptLen = (uint32_t)(4u + uLen + pLen);
    const size_t total = sizeof(TbUnlockVaultHeader) + ptLen;
    if (total > outCap) return -3;

    TbUnlockVaultHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    memcpy(hdr.magic, TB_UNLOCK_MAGIC, 8u);
    hdr.version = TB_UNLOCK_VERSION;
    hdr.kind = (uint32_t)kind;
    hdr.iterations = iterations ? iterations : TB_UNLOCK_PBKDF_ITER;
    hdr.ct_len = ptLen;

    if (SecRandomCopyBytes(kSecRandomDefault, sizeof(hdr.salt), hdr.salt) != errSecSuccess ||
        SecRandomCopyBytes(kSecRandomDefault, sizeof(hdr.iv), hdr.iv) != errSecSuccess) {
        return -4;
    }

    uint8_t encKey[32], macKey[32];
    if (tb_unlock_derive_keys(secret, hdr.salt, hdr.iterations, encKey, macKey) != 0) {
        return -5;
    }

    uint8_t pt[4u + TB_UNLOCK_MAX_USER + TB_UNLOCK_MAX_PASS];
    pt[0] = (uint8_t)(uLen & 0xffu);
    pt[1] = (uint8_t)((uLen >> 8) & 0xffu);
    pt[2] = (uint8_t)(pLen & 0xffu);
    pt[3] = (uint8_t)((pLen >> 8) & 0xffu);
    memcpy(pt + 4u, username, uLen);
    memcpy(pt + 4u + uLen, password, pLen);

    uint8_t *ct = outBuf + sizeof(TbUnlockVaultHeader);
    int rc = tb_unlock_aes_ctr(encKey, hdr.iv, pt, ct, ptLen);
    tb_unlock_wipe(pt, sizeof(pt));
    if (rc == 0) {
        tb_unlock_compute_tag(macKey, &hdr, ct, ptLen, hdr.tag);
        memcpy(outBuf, &hdr, sizeof(hdr));
        *outLen = total;
    }
    tb_unlock_wipe(encKey, sizeof(encKey));
    tb_unlock_wipe(macKey, sizeof(macKey));
    return rc;
}

// Verify & unseal vault in-place (updates hdr->fail_count / hdr->lockout_until on mismatch).
// Returns: 0 = unlocked, 1 = wrong secret (check remaining lockout), 2 = locked out, <0 = corrupt/invalid.
static inline int tb_unlock_verify(uint8_t *vaultBuf, size_t vaultLen,
                                   const char *secret, uint64_t nowSec,
                                   char *outUser, size_t userCap,
                                   char *outPass, size_t passCap,
                                   uint64_t *outLockoutRem) {
    if (outLockoutRem) *outLockoutRem = 0u;
    if (!vaultBuf || vaultLen < sizeof(TbUnlockVaultHeader) || !secret || !outUser || !outPass) {
        return -1;
    }
    TbUnlockVaultHeader hdr;
    memcpy(&hdr, vaultBuf, sizeof(hdr));
    if (memcmp(hdr.magic, TB_UNLOCK_MAGIC, 8u) != 0 || hdr.version != TB_UNLOCK_VERSION) {
        return -2;
    }
    if (hdr.ct_len < 6u || hdr.ct_len > (4u + TB_UNLOCK_MAX_USER + TB_UNLOCK_MAX_PASS) ||
        sizeof(TbUnlockVaultHeader) + hdr.ct_len != vaultLen) {
        return -3;
    }
    if (hdr.lockout_until > nowSec + 900u) {
        // Re-anchor lockout deadline if wall clock jumped backwards on an RTC-less boot.
        hdr.lockout_until = nowSec + 900u;
        memcpy(vaultBuf, &hdr, sizeof(hdr));
    }
    const uint64_t rem = tb_unlock_remaining_lockout(&hdr, nowSec);
    if (rem > 0u) {
        if (outLockoutRem) *outLockoutRem = rem;
        return 2;
    }

    uint8_t encKey[32], macKey[32], expectTag[TB_UNLOCK_TAG_LEN];
    if (tb_unlock_derive_keys(secret, hdr.salt, hdr.iterations, encKey, macKey) != 0) {
        return -4;
    }
    const uint8_t *ct = vaultBuf + sizeof(TbUnlockVaultHeader);
    tb_unlock_compute_tag(macKey, &hdr, ct, hdr.ct_len, expectTag);

    if (timingsafe_bcmp(expectTag, hdr.tag, TB_UNLOCK_TAG_LEN) != 0) {
        tb_unlock_wipe(encKey, sizeof(encKey));
        tb_unlock_wipe(macKey, sizeof(macKey));
        tb_unlock_wipe(expectTag, sizeof(expectTag));
        hdr.fail_count += 1u;
        const uint64_t lockSec = tb_unlock_lockout_seconds(hdr.fail_count);
        hdr.lockout_until = lockSec ? (nowSec + lockSec) : 0u;
        memcpy(vaultBuf, &hdr, sizeof(hdr));
        if (outLockoutRem) *outLockoutRem = lockSec;
        return 1;
    }

    uint8_t pt[4u + TB_UNLOCK_MAX_USER + TB_UNLOCK_MAX_PASS];
    int rc = tb_unlock_aes_ctr(encKey, hdr.iv, ct, pt, hdr.ct_len);
    tb_unlock_wipe(encKey, sizeof(encKey));
    tb_unlock_wipe(macKey, sizeof(macKey));
    tb_unlock_wipe(expectTag, sizeof(expectTag));
    if (rc != 0) {
        tb_unlock_wipe(pt, sizeof(pt));
        return -5;
    }

    const uint32_t uLen = (uint32_t)pt[0] | ((uint32_t)pt[1] << 8);
    const uint32_t pLen = (uint32_t)pt[2] | ((uint32_t)pt[3] << 8);
    if (uLen == 0u || pLen == 0u || 4u + uLen + pLen != hdr.ct_len ||
        uLen + 1u > userCap || pLen + 1u > passCap) {
        tb_unlock_wipe(pt, sizeof(pt));
        return -6;
    }
    memcpy(outUser, pt + 4u, uLen);
    outUser[uLen] = '\0';
    memcpy(outPass, pt + 4u + uLen, pLen);
    outPass[pLen] = '\0';
    tb_unlock_wipe(pt, sizeof(pt));

    hdr.fail_count = 0u;
    hdr.lockout_until = 0u;
    memcpy(vaultBuf, &hdr, sizeof(hdr));
    return 0;
}

#ifdef __cplusplus
}
#endif
