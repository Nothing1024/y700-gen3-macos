// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only handoff checks for the two display streams and the USB controller.
#pragma once
#include <stdint.h>

// ARM IHI 0062D.c 9-197, CR0[19:16] only affects bypass attributes when
// MTCFG[20] is set. It is clear in both observed CR0 handoffs. No CR0 writes.
inline bool tb321fu_apps_cr0(uint32_t word) {
    return word==0x2f0406u || word==0x2b0406u;
}
struct Tb321fuDomain {
    uint32_t bank = 0, match = 0, stream = 0, users = 0, matches = 0;
    uint32_t cbar = 0, cba2r = 0, control = 0, fsr = 0, tcr = 0;
    bool exclusive(uint32_t wantedBank, uint32_t wantedMatch) const {
        return users == 1 && matches == 1 && bank == wantedBank &&
               match == wantedMatch && stream == wantedBank &&
               ((cbar >> 16) & 3u) == 1u && (cba2r & 1u) &&
               !(control & 1u) && !(fsr & 0xc00001feu);
    }
};

template<class Page>
bool tb321fu_domain(const Page &sm, const Page &attr, const Page &cb, uint32_t bank, uint32_t sid, Tb321fuDomain &out) {
    // IDR0/1 match the read-only Stage 3A observation on TB321FU.
    if (sm.get(0x20) != 0x4c017e6bu || sm.get(0x24) != 0x60000047u ||
        sm.get(0x28) != 0x5111u || (sm.get(0) & 1u)) return false;
    out = {};
    out.bank = bank;
    for (unsigned i=0; i<107; ++i) {
        uint32_t match=sm.get(0x800+4*i);
        if (!(match>>31)) continue;
        uint32_t stream=sm.get(0xc00+4*i);
        if ((stream&0xffu) == bank) ++out.users;
        uint32_t mask=(match>>16)&0x7fffu;
        if ((match^sid)&0x7fffu&~mask) continue;
        ++out.matches;
        out.match=match;
        out.stream=stream;
    }
    if (out.users!=1 || out.matches!=1 || out.stream!=bank) return false;
    out.cbar=attr.get(4*bank);
    out.cba2r=attr.get(0x800+4*bank);
    out.control=cb.get(0);
    out.tcr=cb.get(0x30);
    out.fsr=cb.get(0x58);
    return true;
}
