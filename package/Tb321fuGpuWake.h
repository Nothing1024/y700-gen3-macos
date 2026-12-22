// SPDX-License-Identifier: BSD-2-Clause-Patent
// For the separate timed 120 Hz test only. The display work loop owns attach,
// arm, disarm and detach. GPU completion can arrive on other CPUs. A wake
// schedules the usual fence query, never authorizes presenting a surface.
#pragma once
#include <stdint.h>
namespace tb_gpu {
struct Wake {
    using Callback=void (*)(void *);
    struct Totals {
        unsigned armed,fromGpu,fromCheck,replaced,canceled,unknown,ignored,pending,delivered;
    };
    Callback callback=nullptr;
    void *context=nullptr;
    unsigned generation=0,ticket=0,readers=0;
    unsigned armed=0,fromGpu=0,fromCheck=0,replaced=0,canceled=0,unknown=0,ignored=0,delivered=0;

    static unsigned read(const unsigned &v){return __atomic_load_n(&v,__ATOMIC_RELAXED);}
    static void inc(unsigned &v){__atomic_add_fetch(&v,1u,__ATOMIC_RELAXED);}
    Totals totals()const {
        return {read(armed),read(fromGpu),read(fromCheck),read(replaced),read(canceled),
                read(unknown),read(ignored),read(ticket)?1u:0u,read(delivered)};
    }
    void disarm() {
        if(__atomic_exchange_n(&ticket,0u,__ATOMIC_SEQ_CST))inc(canceled);
    }
    template<class Pause>
    void install(Callback cb,void *ctx,Pause pause) {
        disarm();
        // No new reader can claim the cleared ticket. Keep the context until
        // the last callback that claimed an earlier ticket has returned.
        while(__atomic_load_n(&readers,__ATOMIC_SEQ_CST))pause();
        context=cb?ctx:nullptr;
        callback=cb;
    }
    void dispatch(bool check) {
        if(check)inc(fromCheck);else inc(fromGpu);
        if(callback){inc(delivered);callback(context);}
    }
    void signal() {
        __atomic_add_fetch(&readers,1u,__ATOMIC_SEQ_CST);
        if(__atomic_exchange_n(&ticket,0u,__ATOMIC_SEQ_CST))dispatch(false);
        else inc(ignored);
        __atomic_sub_fetch(&readers,1u,__ATOMIC_SEQ_CST);
    }
    template<class Progress>
    void arm(uint32_t target,bool surface,Progress progress) {
        if(!callback)return;
        if(!++generation)++generation;
        const unsigned id=generation;
        inc(armed);
        // Exchange pairs with the producer's exchange even if completion
        // raced just before registration. There is no MMIO or wait here.
        if(__atomic_exchange_n(&ticket,id,__ATOMIC_SEQ_CST))inc(replaced);
        uint32_t retired=0;
        if(surface || !progress(retired)){inc(unknown);return;}
        if(int32_t(retired-target)<0)return;
        unsigned expected=id;
        if(__atomic_compare_exchange_n(&ticket,&expected,0u,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST))
            dispatch(true);
    }
};
}
