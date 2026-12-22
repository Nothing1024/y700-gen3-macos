// SPDX-License-Identifier: BSD-2-Clause-Patent
// A fixed 20-client table, no allocation or data from GPU buffers.
// PID is only a local join key. The terminal report contains aggregates.
#pragma once
#include <stdint.h>
namespace tb_poster {
enum Action : unsigned {Mount=1,Close,Method,Failed,Exit,OpenNote,CacheNote,PerfNote,ErrorNote};
enum Step : unsigned {Missing=0,Mounted,Device,Buffer,Queue,Opened,Cache,Compiler,Submitted,Waited};
constexpr unsigned kLimit=20,kGroups=8;
constexpr uint64_t ticksPerMs=19200;
struct Row {
    uint64_t first,last,exit,lastMethod,lastFailure;
    unsigned key,opens,closes,openNotes,cacheNotes,queues,submits,waits;
    unsigned activity,apiFaults,submitFaults,errorNotes,failKinds,end;
};
struct Group {
    unsigned count,step,activity,failKinds,end;
};
struct Totals {
    unsigned invalid,clients,mounted,opens,closes,openNotes,cacheNotes,queues,submits,waits;
    unsigned apiFaults,submitFaults,errorNotes,exits,matched,firstOpen,lastOpen,firstExit,lastExit;
    unsigned minSpan,maxSpan,firstSubmit,n;
    Group groups[kGroups];
};

template<typename T> inline T load(const T &v){return __atomic_load_n(&v,__ATOMIC_ACQUIRE);}
inline void inc(unsigned &v){__atomic_fetch_add(&v,1u,__ATOMIC_RELAXED);}
inline void addBits(unsigned &v,unsigned n){__atomic_fetch_or(&v,n,__ATOMIC_RELAXED);}
struct Journal {
    Row rows[kLimit];
    uint64_t firstSubmit;
    unsigned writing,serial,bad;
    void mark(unsigned reason){addBits(bad,reason);}
    void order(uint64_t &v,uint64_t value,bool earliest){
        uint64_t prev=load(v);
        for(unsigned k=0;k<8;++k){
            if(prev && (earliest?prev<=value:prev>=value))return;
            if(__atomic_compare_exchange_n(&v,&prev,value,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return;
        }
        mark(1);
    }
    Row *claim(unsigned key){
        for(auto &r:rows){
            unsigned was=load(r.key);
            if(was==key)return &r;
            if(!was && (__atomic_compare_exchange_n(&r.key,&was,key,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE) ||
                        was==key))return &r;
        }
        return nullptr;
    }
    void success(Row &r,unsigned step,uint64_t ticks){
        addBits(r.activity,1u<<step);
        order(r.last,(ticks<<4)|step,false);
    }
    void append(unsigned key,unsigned action,unsigned value,uint64_t ticks){
        if(!ticks || ticks>>56 || !key || key>0x7fffffffu || action<Mount || action>ErrorNote){
            mark(2);return;
        }
        __atomic_fetch_add(&writing,1u,__ATOMIC_SEQ_CST);
        Row *r=claim(key);
        if(!r)mark(4);
        else switch(action){
        case Mount:
            inc(r->opens);order(r->first,ticks,true);success(*r,Mounted,ticks);break;
        case Close:inc(r->closes);break;
        case OpenNote:inc(r->openNotes);success(*r,Opened,ticks);break;
        case CacheNote:inc(r->cacheNotes);success(*r,Cache,ticks);break;
        case PerfNote:success(*r,Compiler,ticks);break;
        case ErrorNote:
            if(value>3u)mark(8);
            else {inc(r->errorNotes);addBits(r->failKinds,1u<<(6u+value));}
            break;
        case Method:
            // Only successful non-teardown calls are progress. A wait
            // cannot prove that a particular image reached a display.
            switch(value){
            case 1:case 15:success(*r,Device,ticks);break;
            case 2:case 3:case 13:case 16:success(*r,Buffer,ticks);break;
            case 11:inc(r->queues);success(*r,Queue,ticks);break;
            case 5:case 19:
                inc(r->submits);success(*r,Submitted,ticks);order(firstSubmit,ticks,true);break;
            case 6:inc(r->waits);success(*r,Waited,ticks);break;
            default:mark(8);break;
            }
            if(value<32)order(r->lastMethod,(ticks<<5)|value,false);
            break;
        case Failed:{
            unsigned kind=value>>8;
            if(kind<1 || kind>5 || !(value&255u) || (value&255u)>20)mark(8);
            else {
                inc(r->apiFaults);addBits(r->failKinds,1u<<kind);
                if((value&255u)==5u || (value&255u)==19u)inc(r->submitFaults);
                order(r->lastFailure,(ticks<<8)|(kind<<5)|(value&31u),false);
            }
            break;
        }
        case Exit:{
            unsigned zero=0;
            if(value>=0x80000u ||
               !__atomic_compare_exchange_n(&r->end,&zero,value|0x80000u,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)){
                mark(16);break;
            }
            __atomic_store_n(&r->exit,ticks,__ATOMIC_RELEASE);
            break;
        }
        }
        __atomic_fetch_add(&serial,1u,__ATOMIC_SEQ_CST);
        __atomic_fetch_sub(&writing,1u,__ATOMIC_SEQ_CST);
    }
    static void bounds(unsigned &low,unsigned &high,unsigned when,unsigned n){
        if(n==1 || when<low)low=when;
        if(n==1 || when>high)high=when;
    }
    static void combine(Totals &s,Group key){
        for(unsigned i=0;i<s.n;i++){
            auto &v=s.groups[i];
            if(v.step==key.step && v.activity==key.activity && v.failKinds==key.failKinds && v.end==key.end){
                ++v.count;return;
            }
        }
        if(s.n==kGroups){s.invalid|=32;return;}
        s.groups[s.n++]=key;
    }
    Totals read(uint64_t epoch) const {
        Totals s{};
        const unsigned start=__atomic_load_n(&serial,__ATOMIC_SEQ_CST);
        if(!epoch || __atomic_load_n(&writing,__ATOMIC_SEQ_CST))s.invalid|=64;
        for(const auto &r:rows){
            if(!load(r.key))continue;
            ++s.clients;
            const unsigned opened=load(r.opens),closed=load(r.closes);
            s.opens+=opened;s.closes+=closed;
            s.openNotes+=load(r.openNotes);s.cacheNotes+=load(r.cacheNotes);
            s.queues+=load(r.queues);s.submits+=load(r.submits);s.waits+=load(r.waits);
            s.apiFaults+=load(r.apiFaults);s.submitFaults+=load(r.submitFaults);s.errorNotes+=load(r.errorNotes);
            const uint64_t a=load(r.first),b=load(r.exit),last=load(r.last);
            const uint64_t api=load(r.lastMethod),failure=load(r.lastFailure);
            const unsigned step=unsigned(last&15u),act=load(r.activity),why=load(r.end);
            const uint64_t end=last>>4;
            if((opened!=0)!=(a!=0) || (b!=0)!=(why!=0) || closed>opened ||
               (!a && (!b || act)) || (a && (a<epoch || !step || end<a || !(act&(1u<<step)))) ||
               (api && ((api>>5)>end || (api>>5)<a)) ||
               (failure && (!a || (failure>>8)<a || (b && (failure>>8)>b) ||
                            ((failure>>8)-epoch)/ticksPerMs>610000ull)) ||
               (b && (b<epoch || (a && (end>b || a>b)))) ||
               (a && (a-epoch)/ticksPerMs>610000ull) || (b && (b-epoch)/ticksPerMs>610000ull) ||
               (end && (end-epoch)/ticksPerMs>610000ull)) {
                s.invalid|=128;continue;
            }
            if(a)bounds(s.firstOpen,s.lastOpen,unsigned((a-epoch)/ticksPerMs),++s.mounted);
            if(b)bounds(s.firstExit,s.lastExit,unsigned((b-epoch)/ticksPerMs),++s.exits);
            if(a && b)bounds(s.minSpan,s.maxSpan,unsigned((b-a)/ticksPerMs),++s.matched);
            combine(s,{1,step|(unsigned(api&31u)<<4)|(unsigned(failure&255u)<<9),act,load(r.failKinds),why});
        }
        const auto sent=load(firstSubmit);
        if((sent!=0)!=(s.submits!=0) || (sent && (sent<epoch || (sent-epoch)/ticksPerMs>610000ull)))
            s.invalid|=128;
        else if(sent)s.firstSubmit=unsigned((sent-epoch)/ticksPerMs);
        s.invalid|=load(bad);
        if(__atomic_load_n(&writing,__ATOMIC_SEQ_CST) || __atomic_load_n(&serial,__ATOMIC_SEQ_CST)!=start)
            s.invalid|=256;
        return s;
    }
};
static_assert(sizeof(Journal)<=2048,"small bounded counter table");
static_assert(sizeof(Totals)<=256,"bounded terminal stack");
}
