// SPDX-License-Identifier: BSD-2-Clause-Patent
// Diagnostic only. This calls the same publisher once and never reads the
// scheduler directly, retries a lock, or substitutes an earlier counter.
#pragma once
#include <stdint.h>
extern "C" bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *);
namespace tb_fence {
static inline char read(uint32_t *submitted,uint32_t *retired) {
    uint32_t detail[3]={0,0,4};
    const bool ok=native_adreno_fences_detail(submitted,retired,detail);
    if(!ok) {
        switch(detail[2]) {
            case 0:return 'P'; // publisher unavailable
            case 1:return 'L'; // publisher lock busy
            case 3:return 'U'; // no progress result
            default:return 'X';
        }
    }
    if(detail[2]!=2)return 'X';
    if(*retired>*submitted)return 'R';
    return 'V';
}
// A single watchdog thread owns these fixed-size records. Keep one character
// per 5 s heartbeat even when early LIVE lines have left the circular log.
struct History {
    char reads[121];
    uint32_t n,lastSubmitted,lastRetired;
    bool invalidLength;
    void sample(unsigned t,uint32_t opened,uint32_t *submitted,uint32_t *retired) {
        char result=read(submitted,retired);
        if(n>=120 || t!=(n+1)*5){ invalidLength=true;return; }
        if(result=='V') {
            if(*submitted<lastSubmitted || *retired<lastRetired)result='D';
            lastSubmitted=*submitted;
            lastRetired=*retired;
        } else if(result=='P' && !opened && t<=15 && (!n || reads[n-1]=='N')) {
            result='N'; // before startup, no measurement
        }
        reads[n++]=result;
        reads[n]=0;
    }
};
} // namespace tb_fence
