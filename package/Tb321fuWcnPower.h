// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU, DTBO 36, CNSS Kiwi on PCIe0. Initial requests verified by
// sample 57633222. Only a zero application vote may be temporarily used.
// The radio enable outputs stay untouched in the supply-only experiment.
#pragma once
#include <stdint.h>
namespace tb_wcn {
constexpr unsigned supplies=7, fields=3, count=supplies*fields;
constexpr uint32_t base[supplies]={0x43f00,0x40a00,0x40300,0x40400,0x41e00,0x40200,0x40600};
constexpr uint32_t millivolts[supplies]={940,1800,976,916,1200,1316,1864};
constexpr unsigned order[fields]={0,2,1}; // voltage, mode, enable
// Bluetooth in DTB 6 aliases AON, DIG and RFA0P8 to S3C. Do not
// request WLAN's S4I or S2C for a Bluetooth-only exercise.
#ifdef TB321FU_BT_RAILS
constexpr bool selected(unsigned i){return i<count && (i/fields!=0 && i/fields!=2);}
constexpr unsigned requests=15;
#else
constexpr bool selected(unsigned i){return i<count;}
constexpr unsigned requests=count;
#endif
constexpr uint32_t address(unsigned i) {return base[i/fields]+4*order[i%fields];}
constexpr uint32_t value(unsigned i) {return i%fields==0?millivolts[i/fields]:i%fields==1?7:1;}
constexpr bool allowed(uint32_t addr,uint32_t data) {
    for(unsigned i=0;i<count;++i)if(selected(i) && addr==address(i))return !data || data==value(i);
    return false;
}
inline bool eligible(const uint32_t *bases,const uint32_t (&snapshot)[supplies][fields]) {
    if(!bases)return false;
    for(unsigned i=0;i<supplies;++i) {
        if(bases[i]!=base[i])return false;
        for(auto item:snapshot[i])if(item)return false;
    }
    return true;
}
struct Test {
    unsigned applied=0,restored=0,reads=0,rollback=0,bad=0;
    int callback=0;
    template<class Request> bool verify(Request &request,unsigned i,uint32_t expected) {
        uint32_t response=~0u;
        if(!request(address(i),false,response))return false;
        ++reads;
        return (response&0x7fffffffu)==expected;
    }
    // A timeout can follow an accepted request. Try to release that vote too,
    // but never write after a conflicting readback or a quarantined transaction.
    template<class Request,class Hold>
    int run(const uint32_t *bases,const uint32_t (&initial)[supplies][fields],Request &request,Hold &hold) {
        if(!eligible(bases,initial) || applied || restored || reads || rollback || bad)return 20;
        unsigned n=0;
        for(unsigned i=0;i<count;++i) {
            if(!selected(i))continue;
            if(!verify(request,i,0)){bad=i+1;break;}
            n=i+1;
            uint32_t v=value(i);
            if(!request(address(i),true,v) || !verify(request,i,value(i))){bad=i+1;break;}
            ++applied;
        }
        if(!bad)callback=hold();
        while(n) {
            const auto i=--n;
            if(!selected(i))continue;
            uint32_t current=~0u;
            if(!request(address(i),false,current)){++rollback;continue;}
            ++reads;
            current&=0x7fffffffu;
            if(current==0)continue;
            if(current!=value(i)){++rollback;continue;}
            uint32_t zero=0;
            if(!request(address(i),true,zero) || !verify(request,i,0)){++rollback;continue;}
            ++restored;
        }
        // Final independent pass covers the entire selection even after failure.
        for(unsigned i=0;i<count;++i)if(!verify(request,i,0))++rollback;
        if(rollback)return 21;
        if(bad || applied!=requests || restored!=requests || reads!=requests*4+count)return 22;
        return callback;
    }
};
}
