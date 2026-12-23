/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * TB321FU (SM8650P / WCN7850) zero-kernel-dependency Bluetooth protocol helpers:
 *   - Tb321fuBtTxGuard: HCI TX fault/stall circuit breaker + cooldown auto-recovery
 *   - Tb321fuBtLeSec:   Silent BLE peripheral GATT pairing assist (1500 ms ATT error 0x05)
 *   - Tb321fuBtFwRetry: Bounded controller firmware bring-up retry policy
 *   - tb321fu_bt_build_enh_sco_from_0428: Legacy 0x0428 -> Enhanced 0x043D HCI-path SCO translation
 *
 * Shared directly between package/Tb321fuBluetooth.cpp (XNU kernel) and
 * tests/test_bt_proto.py (host clang++ ASan+UBSan test suite).
 */
#ifndef TB321FU_BT_PROTO_H
#define TB321FU_BT_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TB321FU_BT_TXGUARD_TRIP_FAILS    3u
#define TB321FU_BT_TXGUARD_COOLDOWN_MS   3000u
#define TB321FU_BT_TXGUARD_MAX_AUTO      5u
#define TB321FU_BT_TXGUARD_STALL_MS      2500u

#define TB321FU_BT_LESEC_LINKS_MAX       8u
#define TB321FU_BT_LESEC_WAIT_MS         1500u
#define TB321FU_BT_LESEC_ERR_INSUFF_AUTH 0x05u

/* ATT client requests that expect a server response (BT Core 5.4 Vol 3 Part F §3.4.8) */
#define TB321FU_BT_ATT_REQ_MASK \
    ((1ULL << 0x02) | (1ULL << 0x04) | (1ULL << 0x06) | (1ULL << 0x08) | \
     (1ULL << 0x0a) | (1ULL << 0x0c) | (1ULL << 0x0e) | (1ULL << 0x10) | \
     (1ULL << 0x12) | (1ULL << 0x16) | (1ULL << 0x18) | (1ULL << 0x20))
#define TB321FU_BT_ATT_RSP_MASK ((TB321FU_BT_ATT_REQ_MASK << 1) | (1ULL << 0x01))

static inline uint16_t tb321fu_bt_rd16(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

/* ---- 1. Firmware bring-up retry policy ---- */
typedef struct {
    uint32_t attempts;
    uint32_t max_attempts;
    uint32_t total_retries;
} Tb321fuBtFwRetry;

static inline void tb321fu_bt_fw_retry_init(Tb321fuBtFwRetry *r, uint32_t max_attempts) {
    r->attempts = 0u;
    r->max_attempts = max_attempts ? max_attempts : 3u;
    r->total_retries = 0u;
}

static inline bool tb321fu_bt_fw_retry_on_fail(Tb321fuBtFwRetry *r) {
    r->attempts++;
    if (r->attempts < r->max_attempts) {
        r->total_retries++;
        return true;
    }
    return false;
}

/* ---- 2. TX stall/fault circuit breaker & self-heal guard ---- */
typedef struct {
    uint32_t consec_fail;
    uint32_t total_fail;
    uint32_t trips;
    uint32_t recoveries;
    uint32_t consec_recoveries;
    uint32_t last_recover_ms;
    bool     wedged;
    bool     recover_pending;
    bool     hw_err_pending;
} Tb321fuBtTxGuard;

static inline void tb321fu_bt_txguard_init(Tb321fuBtTxGuard *g) {
    memset(g, 0, sizeof(*g));
}

static inline void tb321fu_bt_txguard_on_ok(Tb321fuBtTxGuard *g) {
    g->consec_fail = 0u;
    g->consec_recoveries = 0u;
    g->wedged = false;
}

static inline bool tb321fu_bt_txguard_on_fail(Tb321fuBtTxGuard *g, uint32_t now_ms) {
    g->total_fail++;
    g->consec_fail++;
    if (!g->wedged && g->consec_fail >= TB321FU_BT_TXGUARD_TRIP_FAILS) {
        g->wedged = true;
        g->trips++;
        g->hw_err_pending = true;
        if (g->consec_recoveries < TB321FU_BT_TXGUARD_MAX_AUTO &&
            (g->last_recover_ms == 0u ||
             (uint32_t)(now_ms - g->last_recover_ms) >= TB321FU_BT_TXGUARD_COOLDOWN_MS)) {
            g->recover_pending = true;
        }
        return true;
    }
    return false;
}

static inline bool tb321fu_bt_txguard_trip_immediate(Tb321fuBtTxGuard *g, uint32_t now_ms) {
    if (g->consec_fail + 1u < TB321FU_BT_TXGUARD_TRIP_FAILS) {
        g->consec_fail = TB321FU_BT_TXGUARD_TRIP_FAILS - 1u;
    }
    return tb321fu_bt_txguard_on_fail(g, now_ms);
}

static inline bool tb321fu_bt_txguard_should_skip_tx(const Tb321fuBtTxGuard *g) {
    return g->wedged || g->recover_pending;
}

static inline bool tb321fu_bt_txguard_take_hw_err(Tb321fuBtTxGuard *g) {
    if (!g->hw_err_pending) return false;
    g->hw_err_pending = false;
    return true;
}

static inline bool tb321fu_bt_txguard_on_fresh_client(Tb321fuBtTxGuard *g, bool hw_ready, uint32_t now_ms) {
    if (!g->wedged && g->consec_fail == 0u && hw_ready) return false;
    if (g->last_recover_ms == 0u ||
        (uint32_t)(now_ms - g->last_recover_ms) >= TB321FU_BT_TXGUARD_COOLDOWN_MS) {
        g->consec_recoveries = 0u;
        g->recover_pending = true;
        return true;
    }
    return false;
}

static inline void tb321fu_bt_txguard_begin_recovery(Tb321fuBtTxGuard *g, uint32_t now_ms) {
    g->recover_pending = false;
    g->hw_err_pending = false;
    g->wedged = false;
    g->consec_fail = 0u;
    g->last_recover_ms = now_ms ? now_ms : 1u;
    g->consec_recoveries++;
}

static inline void tb321fu_bt_txguard_end_recovery(Tb321fuBtTxGuard *g, bool ok) {
    if (ok) {
        g->recoveries++;
        g->consec_fail = 0u;
        g->wedged = false;
    } else {
        g->wedged = true;
    }
}

/* ---- 3. Silent BLE peripheral GATT security-first assist ---- */
typedef struct {
    uint32_t h1;      /* handle + 1 (0 = free) */
    uint32_t enc;     /* 1 once link is encrypted */
    uint32_t in_acl;  /* inbound ACL packets received from peer */
    uint32_t req;     /* open host ATT request opcode + 1 (0 = none) */
    uint32_t att_h;   /* ATT attribute handle (0 for MTU/Execute) */
    uint32_t req_ms;  /* timestamp when host ATT request was forwarded */
    uint32_t done;    /* 1 once synthetic ATT Error_Response has been emitted */
    uint32_t late;    /* refused ATT opcode + 1 while a late peer reply may arrive */
} Tb321fuBtLeSecSlot;

typedef struct {
    Tb321fuBtLeSecSlot slots[TB321FU_BT_LESEC_LINKS_MAX];
    uint32_t wait_ms;
    uint8_t  err_code;
    uint32_t injected;
    uint32_t dropped_late;
} Tb321fuBtLeSec;

static inline void tb321fu_bt_lesec_init(Tb321fuBtLeSec *s) {
    memset(s, 0, sizeof(*s));
    s->wait_ms = TB321FU_BT_LESEC_WAIT_MS;
    s->err_code = TB321FU_BT_LESEC_ERR_INSUFF_AUTH;
}

static inline void tb321fu_bt_lesec_clear_links(Tb321fuBtLeSec *s) {
    memset(s->slots, 0, sizeof(s->slots));
}

static inline Tb321fuBtLeSecSlot *tb321fu_bt_lesec_find(Tb321fuBtLeSec *s, uint32_t h, bool fresh) {
    Tb321fuBtLeSecSlot *slot = NULL;
    for (uint32_t i = 0; i < TB321FU_BT_LESEC_LINKS_MAX; ++i) {
        if (s->slots[i].h1 == h + 1u) {
            slot = &s->slots[i];
            break;
        }
        if (fresh && !slot && s->slots[i].h1 == 0u) {
            slot = &s->slots[i];
        }
    }
    if (fresh && slot) {
        memset(slot, 0, sizeof(*slot));
        slot->h1 = h + 1u;
    }
    return slot;
}

static inline bool tb321fu_bt_lesec_has_pending_late(const Tb321fuBtLeSec *s) {
    if (!s->wait_ms) return false;
    for (uint32_t i = 0; i < TB321FU_BT_LESEC_LINKS_MAX; ++i) {
        if (s->slots[i].h1 != 0u && s->slots[i].late != 0u) return true;
    }
    return false;
}

static inline void tb321fu_bt_lesec_on_evt(Tb321fuBtLeSec *s, const uint8_t *p, uint32_t n) {
    if (!s->wait_ms || n < 4u || p[0] != 0x04u) return;
    if (p[1] == 0x3eu && n >= 8u && (p[3] == 0x01u || p[3] == 0x0au || p[3] == 0x29u) && p[4] == 0u) {
        uint32_t h = (uint32_t)tb321fu_bt_rd16(p + 5u) & 0x0fffu;
        if (p[7] == 0u) {
            (void)tb321fu_bt_lesec_find(s, h, true); /* central role */
        } else {
            Tb321fuBtLeSecSlot *k = tb321fu_bt_lesec_find(s, h, false);
            if (k) k->h1 = 0u; /* peripheral role */
        }
    } else if ((p[1] == 0x08u || p[1] == 0x59u) && n >= 7u && p[3] == 0u) {
        Tb321fuBtLeSecSlot *k = tb321fu_bt_lesec_find(s, (uint32_t)tb321fu_bt_rd16(p + 4u) & 0x0fffu, false);
        if (k) k->enc = (p[6] != 0u) ? 1u : 0u;
    } else if (p[1] == 0x05u && n >= 7u && p[3] == 0u) {
        Tb321fuBtLeSecSlot *k = tb321fu_bt_lesec_find(s, (uint32_t)tb321fu_bt_rd16(p + 4u) & 0x0fffu, false);
        if (k) k->h1 = 0u;
    }
}

static inline void tb321fu_bt_lesec_on_host_acl(Tb321fuBtLeSec *s, const uint8_t *p, uint32_t n, uint32_t now_ms) {
    if (!s->wait_ms || n < 10u || p[0] != 0x02u) return;
    uint16_t hf = tb321fu_bt_rd16(p + 1u);
    if (((hf >> 12) & 3u) == 1u) return; /* continuation fragment */
    if (tb321fu_bt_rd16(p + 7u) != 4u) return; /* CID 4 = ATT */
    uint8_t op = p[9];
    if (op > 0x20u || !((TB321FU_BT_ATT_REQ_MASK >> op) & 1ULL)) return;
    Tb321fuBtLeSecSlot *k = tb321fu_bt_lesec_find(s, (uint32_t)(hf & 0x0fffu), false);
    if (!k) return;
    k->req = (uint32_t)op + 1u;
    k->att_h = (op == 0x02u || op == 0x18u || n < 12u) ? 0u : (uint32_t)tb321fu_bt_rd16(p + 10u);
    k->req_ms = now_ms;
}

/* Returns true if this inbound ACL frame is a late duplicate ATT response that must be dropped. */
static inline bool tb321fu_bt_lesec_on_chip_acl(Tb321fuBtLeSec *s, const uint8_t *p, uint32_t n) {
    if (!s->wait_ms || n < 5u || p[0] != 0x02u) return false;
    uint16_t hf = tb321fu_bt_rd16(p + 1u);
    Tb321fuBtLeSecSlot *k = tb321fu_bt_lesec_find(s, (uint32_t)(hf & 0x0fffu), false);
    if (!k) return false;
    k->in_acl++;
    if (n < 10u || ((hf >> 12) & 3u) == 1u || tb321fu_bt_rd16(p + 7u) != 4u) return false;
    uint8_t op = p[9];
    if (op > 0x21u || !((TB321FU_BT_ATT_RSP_MASK >> op) & 1ULL)) return false;
    if (op == 0x01u && n < 11u) return false;
    uint32_t to = (op == 0x01u) ? (uint32_t)p[10] : ((uint32_t)op - 1u);
    if (k->req == to + 1u) {
        k->req = 0u;
        return false;
    }
    if (k->late == to + 1u &&
        ((uint32_t)tb321fu_bt_rd16(p + 5u) + 4u == (uint32_t)tb321fu_bt_rd16(p + 3u))) {
        k->late = 0u;
        s->dropped_late++;
        return true;
    }
    return false;
}

static inline bool tb321fu_bt_lesec_waiting(const Tb321fuBtLeSec *s) {
    if (!s->wait_ms) return false;
    for (uint32_t i = 0; i < TB321FU_BT_LESEC_LINKS_MAX; ++i) {
        const Tb321fuBtLeSecSlot *k = &s->slots[i];
        if (k->h1 != 0u && k->req != 0u && !k->enc && k->in_acl == 0u && !k->done) return true;
    }
    return false;
}

typedef bool (*Tb321fuBtEmitFn)(void *ctx, const uint8_t *pkt, size_t len);

static inline void tb321fu_bt_lesec_tick(Tb321fuBtLeSec *s, uint32_t now_ms, Tb321fuBtEmitFn emit, void *ctx) {
    if (!s->wait_ms || !emit) return;
    for (uint32_t i = 0; i < TB321FU_BT_LESEC_LINKS_MAX; ++i) {
        Tb321fuBtLeSecSlot *k = &s->slots[i];
        if (k->h1 == 0u || k->req == 0u || k->enc || k->in_acl != 0u || k->done) continue;
        if ((uint32_t)(now_ms - k->req_ms) < s->wait_ms) continue;
        uint32_t h = k->h1 - 1u;
        uint8_t pkt[14];
        pkt[0]  = 0x02u;
        pkt[1]  = (uint8_t)h;
        pkt[2]  = (uint8_t)(0x20u | ((h >> 8) & 0x0fu)); /* PB=10 first flushable */
        pkt[3]  = 9u;  pkt[4]  = 0u;                      /* ACL len = 9 */
        pkt[5]  = 5u;  pkt[6]  = 0u;                      /* L2CAP len = 5 */
        pkt[7]  = 4u;  pkt[8]  = 0u;                      /* CID = 4 (ATT) */
        pkt[9]  = 0x01u;                                  /* ATT Error_Response */
        pkt[10] = (uint8_t)(k->req - 1u);                 /* Request Opcode in Error */
        pkt[11] = (uint8_t)k->att_h;
        pkt[12] = (uint8_t)(k->att_h >> 8);
        pkt[13] = s->err_code;
        if (emit(ctx, pkt, sizeof(pkt))) {
            k->done = 1u;
            k->late = k->req;
            k->req = 0u;
            s->injected++;
        }
    }
}

/* ---- 4. Legacy 0x0428 -> Enhanced 0x043D HCI-over-UART SCO translation ---- */
static inline uint32_t tb321fu_bt_build_enh_sco_from_0428(const uint8_t *in, uint32_t in_len,
                                                          bool wbs_hint, uint8_t sco_mode,
                                                          uint8_t out[63]) {
    if (!in || !out || in_len < 21u || in[0] != 0x01u ||
        tb321fu_bt_rd16(in + 1u) != 0x0428u || in[3] != 17u) {
        return 0u;
    }
    uint16_t vs = tb321fu_bt_rd16(in + 16u);
    bool is_wbs = (((vs & 0x0003u) == 0x0003u) || wbs_hint) && (sco_mode != 4u);
    bool transparent_hci = is_wbs && (sco_mode == 2u);
    memset(out, 0, 63u);
    out[0] = 0x01u;
    out[1] = 0x3du; /* 0x043D HCI_Enhanced_Setup_Synchronous_Connection */
    out[2] = 0x04u;
    out[3] = 59u;
    memcpy(out + 4u, in + 4u, 10u); /* Connection_Handle (2B) + Tx/Rx Bandwidth (8B) */
    uint8_t airFmt = transparent_hci ? 0x03u : (is_wbs ? 0x05u : 0x02u);
    out[14] = airFmt;
    out[19] = airFmt;
    out[24] = 60u;
    out[26] = 60u;
    uint32_t hostBw = transparent_hci ? 8000u : (is_wbs ? 32000u : 16000u);
    out[28] = (uint8_t)(hostBw & 0xffu);       out[29] = (uint8_t)((hostBw >> 8) & 0xffu);
    out[32] = (uint8_t)(hostBw & 0xffu);       out[33] = (uint8_t)((hostBw >> 8) & 0xffu);
    uint8_t hostFmt = transparent_hci ? 0x03u : 0x04u; /* Transparent or Linear PCM */
    out[36] = hostFmt;
    out[41] = hostFmt;
    uint8_t dataBits = transparent_hci ? 8u : 16u;
    out[46] = dataBits;
    out[48] = dataBits;
    uint8_t pcmFmt = transparent_hci ? 0x00u : 0x02u; /* N/A or 2's complement PCM */
    out[50] = pcmFmt;
    out[51] = pcmFmt;
    out[54] = 0x00u; /* Input_Data_Path = HCI */
    out[55] = 0x00u; /* Output_Data_Path = HCI */
    out[58] = in[14]; out[59] = in[15]; /* Max_Latency */
    out[60] = in[19]; out[61] = in[20]; /* Packet_Type */
    out[62] = in[18];                   /* Retransmission_Effort */
    return 63u;
}

#ifdef __cplusplus
}
#endif
#endif /* TB321FU_BT_PROTO_H */
