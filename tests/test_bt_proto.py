#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan unit tests for Wave 1 BT protocol hardening & Novatek split-SPI read."""
from __future__ import annotations

import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
PKG = ROOT / "package"

HARNESS_CPP = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "Tb321fuBtProto.h"
#include "Tb321fuBtHciShim.h"
extern "C" {
#include "Tb321fuNvtProtocol.h"
}

static void test_txguard() {
    Tb321fuBtTxGuard g;
    tb321fu_bt_txguard_init(&g);
    assert(!tb321fu_bt_txguard_should_skip_tx(&g));
    assert(!tb321fu_bt_txguard_on_fail(&g, 1000));
    assert(!tb321fu_bt_txguard_on_fail(&g, 1100));
    assert(tb321fu_bt_txguard_on_fail(&g, 1200));
    assert(g.wedged && g.trips == 1 && g.recover_pending);
    assert(tb321fu_bt_txguard_take_hw_err(&g));
    assert(!tb321fu_bt_txguard_take_hw_err(&g));
    assert(tb321fu_bt_txguard_should_skip_tx(&g));

    tb321fu_bt_txguard_begin_recovery(&g, 1200);
    assert(!g.recover_pending && !g.wedged);
    tb321fu_bt_txguard_end_recovery(&g, true);
    assert(g.recoveries == 1 && !g.wedged);

    // Cooldown prevents instant re-recovery inside 3000 ms
    assert(tb321fu_bt_txguard_trip_immediate(&g, 2000));
    assert(g.wedged && !g.recover_pending);
    assert(!tb321fu_bt_txguard_on_fresh_client(&g, false, 3000));
    // MAX_AUTO = 5 enforcement when recovery boots succeed but runtime TX keeps stalling
    tb321fu_bt_txguard_init(&g);
    uint32_t t = 10000;
    for (uint32_t i = 0; i < TB321FU_BT_TXGUARD_MAX_AUTO; ++i) {
        assert(tb321fu_bt_txguard_trip_immediate(&g, t));
        assert(g.recover_pending);
        tb321fu_bt_txguard_begin_recovery(&g, t);
        tb321fu_bt_txguard_end_recovery(&g, true);
        t += 4000;
    }
    // 6th stall without any runtime TX progress must NOT schedule another auto-recovery
    assert(tb321fu_bt_txguard_trip_immediate(&g, t));
    assert(!g.recover_pending);
    assert(g.consec_recoveries == TB321FU_BT_TXGUARD_MAX_AUTO);
}

static void test_fw_retry() {
    Tb321fuBtFwRetry r;
    tb321fu_bt_fw_retry_init(&r, 3);
    assert(tb321fu_bt_fw_retry_on_fail(&r));
    assert(tb321fu_bt_fw_retry_on_fail(&r));
    assert(!tb321fu_bt_fw_retry_on_fail(&r));
    assert(r.attempts == 3 && r.total_retries == 2);
}

static void test_sco_0428_translation_and_cs_rewrite() {
    sm8750bt::ErhaiBtHciShim shim;
    // Enable WBS via 0xfc7e
    std::vector<uint8_t> tx = {0x01, 0x7e, 0xfc, 0x01, 0x01};
    size_t pos = 0;
    auto take = [&](uint8_t *dst, uint32_t want) -> size_t {
        size_t n = (tx.size() - pos < want) ? (tx.size() - pos) : want;
        memcpy(dst, tx.data() + pos, n);
        pos += n;
        return n;
    };
    assert(shim.pullFrame(take, 100) == 2);
    assert(shim.scoWbsHint);
    std::vector<uint8_t> rxOut;
    shim.drainRx([&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; });
    assert(rxOut.size() == 7 && rxOut[6] == 0x00);

    // Send legacy 0x0428 (21 bytes)
    tx = {0x01, 0x28, 0x04, 17,
          0x0b, 0x00,             // handle 0x000b
          0x40, 0x1f, 0x00, 0x00, // tx bw 8000
          0x40, 0x1f, 0x00, 0x00, // rx bw 8000
          0x0d, 0x00,             // max latency
          0x60, 0x00,             // voice setting
          0x02,                   // retransmission
          0xc0, 0x03};            // packet type
    pos = 0;
    assert(shim.pullFrame(take, 200) == 1);
    assert(shim.txHave == 63);
    assert(shim.txBuf[0] == 0x01 && shim.txBuf[1] == 0x3d && shim.txBuf[2] == 0x04);
    assert(shim.txBuf[14] == 0x05 && shim.txBuf[36] == 0x04); // mSBC air, Linear PCM host
    assert(shim.txBuf[54] == 0x00 && shim.txBuf[55] == 0x00); // HCI data path
    assert(shim.scoEnhPending && shim.scoTranslated == 1);
    shim.consumeForwarded();

    // Unrelated 0x203d Command Status must NOT be rewritten!
    const uint8_t csOther[7] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x20};
    rxOut.clear();
    shim.forwardRealRx(csOther, sizeof(csOther), [&](const uint8_t *p, size_t n) {
        rxOut.insert(rxOut.end(), p, p + n); return n;
    });
    assert(rxOut.size() == 7 && rxOut[5] == 0x3d && rxOut[6] == 0x20);
    assert(shim.scoEnhPending);

    // Matching 0x043d Command Status MUST be rewritten to 0x0428!
    const uint8_t csSco[7] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04};
    rxOut.clear();
    shim.forwardRealRx(csSco, sizeof(csSco), [&](const uint8_t *p, size_t n) {
        rxOut.insert(rxOut.end(), p, p + n); return n;
    });
    // Concurrent scoEnhPending + scanTrans: scanTrans must still intercept 0x2042 CC,
    // and a mismatched 0x043d CS arriving during scanTrans must still rewrite to 0x0428!
    shim.scoEnhPending = true;
    shim.scanTrans = sm8750bt::ErhaiBtHciShim::ScanTrans::WaitFinalEnable;
    shim.scanReplyOpcode = 0xfdd0u;
    shim.scanReplySub2 = 0x01u;
    shim.scanTargetEnable = 0u;
    const uint8_t csDuringScan[7] = {0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04};
    rxOut.clear();
    shim.forwardRealRx(csDuringScan, sizeof(csDuringScan), [&](const uint8_t *p, size_t n) {
        rxOut.insert(rxOut.end(), p, p + n); return n;
    });
    assert(rxOut.size() == 7 && rxOut[5] == 0x28 && rxOut[6] == 0x04);
    assert(!shim.scoEnhPending);
    assert(shim.scanTrans == sm8750bt::ErhaiBtHciShim::ScanTrans::WaitFinalEnable);
    const uint8_t cc2042[7] = {0x04, 0x0e, 0x04, 0x01, 0x42, 0x20, 0x00};
    rxOut.clear();
    shim.forwardRealRx(cc2042, sizeof(cc2042), [&](const uint8_t *p, size_t n) {
        rxOut.insert(rxOut.end(), p, p + n); return n;
    });
    assert(rxOut.empty()); // intercepted by scanTrans, translated reply queued in rxBuf
    assert(shim.scanTrans == sm8750bt::ErhaiBtHciShim::ScanTrans::Idle);
    shim.drainRx([&](const uint8_t *p, size_t n) { rxOut.insert(rxOut.end(), p, p + n); return n; });
    assert(rxOut.size() == 9 && rxOut[4] == 0xd0 && rxOut[5] == 0xfd);
}

static void test_lesec_silent_ble_and_late_drop() {
    sm8750bt::ErhaiBtHciShim shim;
    std::vector<uint8_t> rxOut;
    auto deliver = [&](const uint8_t *p, size_t n) {
        rxOut.insert(rxOut.end(), p, p + n); return n;
    };

    // LE Connection Complete (handle=0x0041, central role=0x00)
    const uint8_t leConn[22] = {
        0x04, 0x3e, 19, 0x01, 0x00, 0x41, 0x00, 0x00,
        0, 1, 2, 3, 4, 5, 6, 0x18, 0, 0, 0, 0x48, 0, 0
    };
    assert(shim.forwardRealRx(leConn, sizeof(leConn), deliver) == sizeof(leConn));
    assert(shim.isLeHandle(0x0041));

    // Host sends ATT Read By Group Type Request (op=0x10, handle=0x0001) at t=1000ms
    std::vector<uint8_t> tx = {
        0x02, 0x41, 0x20, 11, 0,  // ACL handle=0x41 PB=10 (also tests PB fix -> 00!)
        7, 0, 4, 0,               // L2CAP len=7, CID=4 (ATT)
        0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28
    };
    size_t pos = 0;
    auto take = [&](uint8_t *dst, uint32_t want) -> size_t {
        size_t n = (tx.size() - pos < want) ? (tx.size() - pos) : want;
        memcpy(dst, tx.data() + pos, n);
        pos += n;
        return n;
    };
    assert(shim.pullFrame(take, 1000) == 1);
    assert((shim.txBuf[2] & 0x30) == 0x00); // PB normalized for LE link
    assert(shim.leSecWaiting());
    shim.consumeForwarded();

    // At t=2000ms (<1500ms elapsed): nothing injected yet
    shim.tickLeSec(2000);
    assert(shim.rxAvailable() == 0);

    // At t=2600ms (>=1500ms elapsed): synthetic ATT Error 0x05 injected
    shim.tickLeSec(2600);
    assert(shim.leSec.injected == 1);
    rxOut.clear();
    shim.drainRx(deliver);
    assert(rxOut.size() == 14);
    assert(rxOut[0] == 0x02 && rxOut[1] == 0x41 && rxOut[7] == 4);
    assert(rxOut[9] == 0x01 && rxOut[10] == 0x10 && rxOut[11] == 0x01 && rxOut[13] == 0x05);

    // Late duplicate ATT Read By Group Type Response (op=0x11) from peripheral MUST be dropped!
    const uint8_t lateAcl[15] = {
        0x02, 0x41, 0x20, 10, 0,  // ACL len=10
        6, 0, 4, 0,               // L2CAP len=6 (+4 == 10), CID=4
        0x11, 0x04, 0x01, 0x00, 0x05, 0x00
    };
    rxOut.clear();
    assert(shim.forwardRealRx(lateAcl, sizeof(lateAcl), deliver) == sizeof(lateAcl));
    assert(rxOut.empty());
    assert(shim.leSec.dropped_late == 1);

    // Subsequent normal ACL packet MUST pass through untouched!
    const uint8_t normalAcl[14] = {
        0x02, 0x41, 0x20, 9, 0,
        5, 0, 4, 0,
        0x03, 0x00, 0x02, 0xaa, 0xbb
    };
    rxOut.clear();
    assert(shim.forwardRealRx(normalAcl, sizeof(normalAcl), deliver) == sizeof(normalAcl));
    assert(rxOut.size() == sizeof(normalAcl));

    // Edge case 1: host retries the SAME ATT opcode (0x10) while late==0x11 is armed;
    // valid response must forward WITHOUT double-invoking on_chip_acl or falsely dropping!
    sm8750bt::ErhaiBtHciShim shim2;
    assert(shim2.forwardRealRx(leConn, sizeof(leConn), deliver) == sizeof(leConn));
    pos = 0;
    assert(shim2.pullFrame(take, 1000) == 1);
    shim2.consumeForwarded();
    shim2.tickLeSec(2600);
    assert(shim2.leSec.injected == 1);
    shim2.drainRx([&](const uint8_t *, size_t n) { return n; });
    pos = 0;
    assert(shim2.pullFrame(take, 2700) == 1); // host retries 0x10 -> k->req==0x11 AND k->late==0x11
    shim2.consumeForwarded();
    rxOut.clear();
    assert(shim2.forwardRealRx(lateAcl, sizeof(lateAcl), deliver) == sizeof(lateAcl));
    assert(rxOut.size() == sizeof(lateAcl));
    assert(shim2.leSec.dropped_late == 0); // NOT falsely incremented by double-invocation!

    // Edge case 2: resetSession() mid-lateDropRem MUST preserve lateDropRem so H4 stays synced!
    sm8750bt::ErhaiBtHciShim shim3;
    assert(shim3.forwardRealRx(leConn, sizeof(leConn), deliver) == sizeof(leConn));
    pos = 0;
    assert(shim3.pullFrame(take, 1000) == 1);
    shim3.consumeForwarded();
    shim3.tickLeSec(2600);
    shim3.drainRx([&](const uint8_t *, size_t n) { return n; });
    // Feed only first 11 bytes of a 15-byte late duplicate ACL -> lateDropRem becomes 4
    rxOut.clear();
    assert(shim3.forwardRealRx(lateAcl, 11, deliver) == 11);
    assert(rxOut.empty() && shim3.lateDropRem == 4);
    shim3.resetSession();
    assert(shim3.lateDropRem == 4);
    // Feed remaining 4 bytes of dropped ACL + a valid 7-byte HCI event
    uint8_t tailAndEvt[11];
    memcpy(tailAndEvt, lateAcl + 11, 4);
    const uint8_t goodEvt[7] = {0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
    memcpy(tailAndEvt + 4, goodEvt, 7);
    rxOut.clear();
    assert(shim3.forwardRealRx(tailAndEvt, sizeof(tailAndEvt), deliver) == sizeof(tailAndEvt));
    assert(rxOut.size() == 7 && memcmp(rxOut.data(), goodEvt, 7) == 0);
}

struct MockNvt {
    int splitCalls = 0;
    int fullCalls = 0;
    uint8_t lastHdr[2] = {};
};

static int mock_xfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len) {
    auto *m = static_cast<MockNvt *>(ctx);
    m->fullCalls++;
    if (rx && len >= 2) {
        memset(rx, 0, len);
        for (size_t i = 2; i < len; ++i) rx[i] = uint8_t(0xa0 + (i - 2));
    }
    (void)tx;
    return 0;
}

static int mock_xfer_split(void *ctx, const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    auto *m = static_cast<MockNvt *>(ctx);
    m->splitCalls++;
    assert(tx_len == 2);
    m->lastHdr[0] = tx[0];
    m->lastHdr[1] = tx[1];
    for (size_t i = 0; i < rx_len; ++i) rx[i] = uint8_t(0x50 + i);
    return 0;
}

static void test_nvt_split_spi() {
    MockNvt m{};
    struct tb_nvt_bus bus = {&m, mock_xfer, nullptr, mock_xfer_split};
    uint8_t scratch[256] = {}, rxbuf[256] = {}, frame[TB_NVT_POINT_FRAME_LEN] = {};
    struct tb_nvt_chip c = {};
    c.bus = &bus;
    c.scratch = scratch;
    c.rxbuf = rxbuf;
    assert(tb_nvt_read_point_frame(&c, frame) == 0);
    assert(m.splitCalls == 1 && m.fullCalls == 0);
    assert(m.lastHdr[0] == 0x00 && m.lastHdr[1] == 0x00);
    assert(frame[0] == 0x00 && frame[1] == 0x50 && frame[2] == 0x51);

    // Fallback when xfer_split is NULL
    bus.xfer_split = nullptr;
    assert(tb_nvt_read_point_frame(&c, frame) == 0);
    assert(m.fullCalls == 1 && frame[1] == 0xa0 && frame[2] == 0xa1);
}

int main() {
    test_txguard();
    test_fw_retry();
    test_sco_0428_translation_and_cs_rewrite();
    test_lesec_silent_ble_and_late_drop();
    test_nvt_split_spi();
    printf("ALL WAVE 1 HOST TESTS PASS\n");
    return 0;
}
'''


class Wave1ProtoTests(unittest.TestCase):
    def test_bt_proto_and_nvt_split_spi_asan_ubsan(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = pathlib.Path(td)
            cpp = tdp / "harness.cpp"
            nvt_o = tdp / "nvt.o"
            exe = tdp / "harness"
            cpp.write_text(HARNESS_CPP)
            subprocess.run(
                ["clang", "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
                 "-I", str(PKG), "-c", str(PKG / "Tb321fuNvtProtocol.c"), "-o", str(nvt_o)],
                check=True,
            )
            subprocess.run(
                ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined",
                 "-I", str(PKG), str(cpp), str(nvt_o), "-o", str(exe)],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("ALL WAVE 1 HOST TESTS PASS", out)


if __name__ == "__main__":
    unittest.main()
