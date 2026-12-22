// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only the 600-second physical desktop A/B build includes this file.
// The caller supplies the existing 120-byte local copy and its kernel sender PID.
#pragma once
#include "Tb321fuMetalCounters.h"
#if !defined(TB321FU_QDESK_AB) || TB321FU_QDESK_AB!=1
#error The desktop comparison requires its explicit build flag
#endif
#if defined(TB321FU_APP_CLIENTS) || defined(TB321FU_APP_TIMES) || defined(TB321FU_GPU_WAKE_TEST) || \
    defined(TB321FU_LAYER_TEST) || defined(TB321FU_NV12_SIZES) || defined(TB321FU_ORIENTATION_LAYOUT_TEST)
#error Mixed desktop comparison
#endif
namespace tb_qdesk {
struct Item {
    unsigned n,first,ok,a,b;
};
struct Result {
    unsigned valid,pid,seen[2];
    Item items[2];
};
struct Observations {
    struct Row {unsigned seen,ready;Item item;};
    unsigned armed,owner,invalid;
    Row rows[2];
    void start(unsigned seconds) {
        if(seconds==600u)__atomic_store_n(&armed,1u,__ATOMIC_RELEASE);
    }
    void reject() { __atomic_store_n(&invalid,1u,__ATOMIC_RELEASE); }
    static bool number(tb_metal::Reader &r,unsigned &out) {
        const char *p=r.p;
        if(!r.number(out))return false;
        return *p!='0' || r.p==p+1;
    }
    void add(const char *p,unsigned size,unsigned sender) {
        if(!__atomic_load_n(&armed,__ATOMIC_ACQUIRE) || !p || size<6u || size>120u)return;
        tb_metal::Reader r={p,p+size};
        if(!r.match("TB_R9_"))return;
        Item v{};
        unsigned pid=0,i=0,expect=0;
        if(size!=120u || !sender || sender>2147483647u || !r.match("QDESK pid=") ||
           !number(r,pid) || pid!=sender || !r.match(" i=") || !number(r,i) || (i!=1u && i!=5u) ||
           !r.match(" n=") || !number(r,v.n) || v.n!=(i==1u?4u:57u) ||
           !r.match(" first=") || !number(r,v.first) || v.first!=unsigned(i==5u) ||
           !r.match(" ok=") || !number(r,v.ok) || v.ok>1u ||
           !r.match(" a=") || !number(r,v.a) || !r.match(" b=") || !number(r,v.b) ||
           r.p==r.end || *r.p)return reject();
        for(const char *s=r.p;s<r.end;++s)if(*s)return reject();
        if(!__atomic_compare_exchange_n(&owner,&expect,pid,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)
           && expect!=pid)return reject();
        Row &row=rows[i==5u?1u:0u];
        if(__atomic_fetch_add(&row.seen,1u,__ATOMIC_ACQ_REL)!=0u)return reject();
        if(!v.ok || v.a>=10000000u || v.b>=10000000u)reject();
        row.item=v;
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
    Result read(const tb_metal::Notes &notes) const {
        Result out{};
        out.pid=__atomic_load_n(&owner,__ATOMIC_ACQUIRE);
        const unsigned total=__atomic_load_n(&notes.allocated,__ATOMIC_ACQUIRE);
        if(!out.pid || !__atomic_load_n(&armed,__ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&notes.enabled,__ATOMIC_ACQUIRE) || total>tb_metal::Notes::capacity)return out;
        unsigned opens=0,hits=0;
        bool valid=true;
        for(unsigned i=0;i<total;++i) {
            const auto &e=notes.records[i];
            const auto kind=tb_metal::What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE));
            if(kind==tb_metal::What::Skip) { valid=false;continue; }
            if(kind==tb_metal::What::Open && (e.board || e.pid==out.pid)) {
                if(!e.board || e.pid!=out.pid || e.count!=167u)valid=false;
                ++opens;
            }
            if(kind==tb_metal::What::Hits && e.pid==out.pid && e.count)++hits;
        }
        for(unsigned j=0;j<2;++j) {
            const Row &r=rows[j];
            if(__atomic_load_n(&r.ready,__ATOMIC_ACQUIRE))out.items[j]=r.item;
            else valid=false;
            out.seen[j]=__atomic_load_n(&r.seen,__ATOMIC_ACQUIRE);
            if(out.seen[j]!=1u || !out.items[j].ok)valid=false;
        }
        out.valid=valid && opens==1u && hits && !__atomic_load_n(&invalid,__ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&notes.overflow,__ATOMIC_ACQUIRE) &&
            total==__atomic_load_n(&notes.allocated,__ATOMIC_ACQUIRE);
        return out;
    }
};
static_assert(sizeof(unsigned)==4 && sizeof(Observations)==68,"fixed 32-bit counters");
}
