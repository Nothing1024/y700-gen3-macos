// SPDX-License-Identifier: BSD-2-Clause-Patent
// Numeric boot observations survive ring rollover. Input is the bounded,
// already-copied user driver log note. Never keep names, buffer data or paths.
#pragma once
#include <stdint.h>
namespace tb_metal {
struct Reader {
    const char *p,*end;
    bool match(const char *text) {
        const char *s=p;
        while(*text)if(s>=end || *s++!=*text++)return false;
        p=s;return true;
    }
    bool number(unsigned &value) {
        const char *s=p;
        unsigned v=0;
        while(s<end && *s>='0' && *s<='9') {
            const unsigned d=*s++-'0';
            if(v>(~0u-d)/10)return false;
            v=v*10+d;
        }
        if(p==s)return false;
        p=s;value=v;return true;
    }
    bool finished() const {return p==end || !*p || *p=='\n';}
};
struct Costs {
    struct Row {unsigned ready,first,us[2],cpu[2],bands;};
    unsigned owner,invalid;
    Row rows[7];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid){
        if(!p || n<10 || n>120 || !pid)return;
        Reader r={p,p+n};
        const bool split=r.match("M2A_TBROWS");
        if(!split && !r.match("M2A_TBCOST"))return;
        unsigned i=0,expected=0;
        Row v{};
        if(!r.match(" i=") || !r.number(i) || i>6 || !r.match(" first=") || !r.number(v.first) ||
           v.first!=(i?i&1u:1u) || !r.match(" us=") || !r.number(v.us[0]) ||
           !r.match("/") || !r.number(v.us[1]) || !r.match(" cpu=") || !r.number(v.cpu[0]) ||
           !r.match("/") || !r.number(v.cpu[1]) || (r.p!=r.end && *r.p) ||
           !v.us[0] || !v.us[1] || v.us[0]>1000000 || v.us[1]>1000000 ||
           v.cpu[0]>8000000 || v.cpu[1]>8000000)return reject();
        if(!i && !__atomic_compare_exchange_n(&owner,&expected,pid,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            return reject();
        if(__atomic_load_n(&owner,__ATOMIC_ACQUIRE)!=pid ||
           (i && (__atomic_load_n(&rows[i-1].ready,__ATOMIC_ACQUIRE)!=2 ||
                  rows[i-1].bands!=(split?3u:0u))))return reject();
        auto &d=rows[i];
        expected=0;
        if(!__atomic_compare_exchange_n(&d.ready,&expected,1u,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return reject();
        d.first=v.first;
        d.bands=split?3u:0u;
        for(unsigned j=0;j<2;j++){d.us[j]=v.us[j];d.cpu[j]=v.cpu[j];}
        __atomic_store_n(&d.ready,2u,__ATOMIC_RELEASE);
    }
};
enum class What:unsigned { Skip, Open, Hits, Pixels, Error, Invalid };
struct Event {
    unsigned ready,pid,count,board,w,h,src,pitch,bytes;
#if defined(TB321FU_APP_CLIENTS)
    unsigned program;
#endif
};
#if defined(TB321FU_APP_CLIENTS)
// Keep only a fixed category from a copied Metal open note. No paths, names,
// display content or per-process state are fetched from the system.
struct AppUse {
    enum : unsigned {kOther=0,kBoard,kSpring,kMedia,kFirstApp,kPoster=kFirstApp+6};
    unsigned core[3],pids[3],apps[6],hits,poster,posterPids,other,invalid;
    static unsigned classify(Reader r) {
        if(r.match("backboardd port="))return kBoard;
        if(r.match("SpringBoard port="))return kSpring;
        if(r.match("mediaserverd port="))return kMedia;
        if(r.match("Preferences port="))return kFirstApp;
        if(r.match("MobileSlideShow port="))return kFirstApp+1;
        if(r.match("MobileSafari port="))return kFirstApp+2;
        if(r.match("MobileSMS port="))return kFirstApp+3;
        if(r.match("AppStore port="))return kFirstApp+4;
        if(r.match("Spotlight port="))return kFirstApp+5;
        if(r.match("AegirPoster port="))return kPoster;
        return kOther;
    }
    void opening(const Event *all,unsigned i) {
        const auto &e=all[i];
        bool first=true;
        for(unsigned j=0;j<i;++j) {
            const auto &v=all[j];
            if(What(__atomic_load_n(&v.ready,__ATOMIC_ACQUIRE))!=What::Open || v.pid!=e.pid)continue;
            if(v.program!=e.program)invalid=1;
            first=false;
        }
        if(e.program>=kBoard && e.program<=kMedia) {
            ++core[e.program-kBoard];
            pids[e.program-kBoard]+=first;
        } else if(e.program>=kFirstApp && e.program<kPoster)++apps[e.program-kFirstApp];
        else if(e.program==kPoster){++poster;posterPids+=first;}
        else if(e.program==kOther)++other;
        else invalid=1;
    }
    void hit(const Event &open) {
        if(open.program>=kFirstApp && open.program<kPoster)hits|=1u<<(open.program-kFirstApp);
    }
};
#endif
inline What parse(const char *p,unsigned n,unsigned pid,Event &e) {
    if(!p || !n || n>120 || !pid)return What::Skip;
    Reader r={p,p+n};
    if(!r.match("M2A_"))return What::Skip;
    e.pid=pid;
    if(r.match("OPEN prog=")) {
        Reader test=r;
        e.board=test.match("backboardd port=");
#if defined(TB321FU_APP_CLIENTS)
        e.program=AppUse::classify(r);
#endif
        unsigned length=0,port=0;
        while(r.p<r.end && *r.p && !r.match(" port=")) {
            if(*r.p<' ' || *r.p>126 || ++length>24)return What::Invalid;
            ++r.p;
        }
        if(!length || !r.number(port) || !r.match(" pk=") || !r.number(e.count) ||
           !r.match(" cache="))return What::Invalid;
        return What::Open;
    }
    if(r.match("PERF pid=")) {
        unsigned sender=0,compiled=0,hits=0;
        if(!r.number(sender) || sender!=pid || !r.match(" comp=") || !r.number(compiled) ||
           !r.match(" hits=") || !r.number(hits) || !r.match(" pack=") || !r.number(e.count) ||
           e.count>hits || !r.match(" disk="))return What::Invalid;
        return What::Hits;
    }
    if(r.match("NV12 ")) {
        if(!r.number(e.w) || !r.match("x") || !r.number(e.h) ||
           !r.match(" source=") || !r.number(e.src) || !r.match(" pitch=") || !r.number(e.pitch) ||
           !r.match(" bytes=") || !r.number(e.bytes) || !r.finished() || !e.w || !e.h ||
           e.w>16384 || e.h>16384 || ((e.w|e.h)&1) || e.src<e.w*e.h*3/2 ||
           e.pitch<4*e.w || uint64_t(e.pitch)*e.h>e.bytes)return What::Invalid;
        return What::Pixels;
    }
    if(r.match("CERR") || r.match("MISS") || r.match("FAIL") || r.match("OOM") ||
       r.match("DIAG_HIT UNMAPPED_PIXEL_FORMAT a=0x1f4"))return What::Error;
    return What::Skip;
}
struct Summary {
    unsigned opens,board,pack,pixels,width,height,source,pitch,bytes,errors,incomplete;
    uint64_t hits;
#if defined(TB321FU_APP_CLIENTS)
    AppUse clients;
#endif
};
struct Timer {
    unsigned owner,state,invalid;
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,const Event *records,unsigned count) {
        if(!p || n<11 || n>120)return;
        Reader r={p,p+n};
        if(!r.match("M2A_TBTIMER"))return;
        if(!pid || !r.match(" state=") || r.p==r.end || *r.p<'1' || *r.p>'5')return reject();
        const unsigned code=*r.p++-'0';
        if(r.p!=r.end && *r.p)return reject();
        unsigned opens=0;
        for(unsigned i=0;i<count;++i) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))!=What::Open || e.pid!=pid)continue;
            if(!e.board || e.count!=167)return reject();
            ++opens;
        }
        unsigned expected=0;
        if(opens!=1 || !__atomic_compare_exchange_n(&owner,&expected,pid,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            return reject();
        __atomic_store_n(&state,code,__ATOMIC_RELEASE);
    }
};
struct OState {
    static constexpr unsigned kMax=48;
    unsigned samples,changes;
    unsigned last[4];
    unsigned have;
    struct Row { unsigned a,b,c,d; };
    Row rows[kMax];
    void add(const char *p,unsigned n,unsigned pid) {
        (void)pid;
        if(!p || n<14 || n>120)return;
        Reader r={p,p+n};
        if(!r.match("M2A_OSTATE"))return;
        static const char *const keys[4]={" a="," b="," c="," d="};
        unsigned v[4]={0,0,0,0};
        for(unsigned i=0;i<4;++i) if(!r.match(keys[i]) || !r.number(v[i]))return;
        if(!r.finished())return;
        __atomic_add_fetch(&samples,1u,__ATOMIC_RELAXED);
        if(have && last[0]==v[0] && last[1]==v[1] && last[2]==v[2] && last[3]==v[3])return;
        have=1; for(unsigned i=0;i<4;++i)last[i]=v[i];
        unsigned i=__atomic_load_n(&changes,__ATOMIC_RELAXED);
        if(i>=kMax)return;
        rows[i].a=v[0];rows[i].b=v[1];rows[i].c=v[2];rows[i].d=v[3];
        __atomic_store_n(&changes,i+1,__ATOMIC_RELEASE);
    }
};
struct OGate {
    static constexpr unsigned kMax=48;
    unsigned samples,changes,have;
    unsigned long long last[9];
    struct Row { unsigned long long v[9]; };
    Row rows[kMax];
    static bool hexnum(const char *&s,const char *end,unsigned long long &out) {
        const char *q=s; unsigned long long v=0; int d=0;
        while(q<end) {
            const char c=*q;
            if(c>='0'&&c<='9')d=c-'0'; else if(c>='a'&&c<='f')d=c-'a'+10; else break;
            v=(v<<4)|(unsigned)d; ++q;
        }
        if(q==s)return false;
        s=q; out=v; return true;
    }
    void add(const char *p0,unsigned n,unsigned pid) {
        (void)pid;
        if(!p0 || n<14 || n>220)return;
        Reader r={p0,p0+n};
        if(!r.match("M2A_OGATE"))return;
        static const char *const keys[9]={" e="," i="," l="," d="," u="," r="," c="," f="," h="};
        unsigned long long v[9]={0};
        for(unsigned i=0;i<9;++i) if(!r.match(keys[i])||!hexnum(r.p,r.end,v[i]))return;
        if(!r.finished())return;
        __atomic_add_fetch(&samples,1u,__ATOMIC_RELAXED);
        if(have){ int same=1; for(unsigned i=0;i<9;++i) if(last[i]!=v[i]) same=0; if(same)return; }
        have=1; for(unsigned i=0;i<9;++i)last[i]=v[i];
        unsigned i=__atomic_load_n(&changes,__ATOMIC_RELAXED);
        if(i>=kMax)return;
        for(unsigned j=0;j<9;++j)rows[i].v[j]=v[j];
        __atomic_store_n(&changes,i+1,__ATOMIC_RELEASE);
    }
};
struct OCM {
    static constexpr unsigned kMax=48;
    unsigned samples,changes,have;
    unsigned long long last[6];
    struct Row { unsigned long long v[6]; };
    Row rows[kMax];
    void add(const char *p0,unsigned n,unsigned pid) {
        (void)pid;
        if(!p0 || n<14 || n>220)return;
        Reader r={p0,p0+n};
        if(!r.match("M2A_OCM"))return;
        static const char *const keys[6]={" mg="," mi="," a="," b="," c="," d="};
        unsigned long long v[6]={0};
        for(unsigned i=0;i<6;++i) if(!r.match(keys[i])||!OGate::hexnum(r.p,r.end,v[i]))return;
        if(!r.finished())return;
        __atomic_add_fetch(&samples,1u,__ATOMIC_RELAXED);
        if(have){ int same=1; for(unsigned i=0;i<6;++i) if(last[i]!=v[i]) same=0; if(same)return; }
        have=1; for(unsigned i=0;i<6;++i)last[i]=v[i];
        unsigned i=__atomic_load_n(&changes,__ATOMIC_RELAXED);
        if(i>=kMax)return;
        for(unsigned j=0;j<6;++j)rows[i].v[j]=v[j];
        __atomic_store_n(&changes,i+1,__ATOMIC_RELEASE);
    }
};
struct OHook {
    unsigned ohk, ohkr, cmt, cmt_last, cmt_state;
    void add(const char *p,unsigned n,unsigned pid) {
        (void)pid;
        if(!p || n<8 || n>220)return;
        Reader r={p,p+n};
        if(r.match("M2A_OHK ")){ __atomic_add_fetch(&ohk,1u,__ATOMIC_RELAXED); return; }
        if(r.match("M2A_OHKR ")){ __atomic_add_fetch(&ohkr,1u,__ATOMIC_RELAXED); return; }
        if(r.match("M2A_CMT ")){
            unsigned c=0,s=0;
            if(r.match("c=") && r.number(c) && r.match(" s=") && r.number(s)){
                cmt_last=c; cmt_state=s;
                __atomic_add_fetch(&cmt,1u,__ATOMIC_RELAXED);
            }
            return;
        }
    }
};

// One serial sender on the compositor's timer queue. Time observations on the
// kernel's counter, the same one used by the board's motion submission log.
struct OrientationWatch {
    static constexpr unsigned capacity=180;
    struct Row {
        uint64_t ticks;
        unsigned success,errors,flags,direction,service;
        bool differs(const Row &other) const {
            return success!=other.success || errors!=other.errors ||
                   flags!=other.flags || direction!=other.direction;
        }
    };
    unsigned owner,count,invalid,writing;
    Row rows[capacity];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,uint64_t ticks,const Event *records,unsigned size) {
        if(!p || n<7 || n>120)return;
        Reader r={p,p+n};
        if(!r.match("M2A_CMW"))return;
        unsigned index=0;
        Row v{};
        v.ticks=ticks;
        if(!ticks || !pid || !r.match(" i=") || !r.number(index) || index>=capacity ||
           !r.match(" ok=") || !r.number(v.success) || !r.match(" err=") || !r.number(v.errors) ||
           !r.match(" state=") || !r.number(v.flags) || v.flags>15 ||
           !r.match(" dir=") || !r.number(v.direction) || v.direction>6 ||
           (!v.success && v.direction))return reject();
        if(r.p!=r.end && *r.p && (!r.match(" hid=") || !r.number(v.service) ||
           !v.service || v.service>2047 || (r.p!=r.end && *r.p)))return reject();
        unsigned expected=0;
        if(!__atomic_compare_exchange_n(&writing,&expected,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))
            return reject();
        unsigned opens=0;
        if(!index)for(unsigned i=0;i<size;++i) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(index!=count || (!index && opens!=1) || (index &&
           (pid!=owner || ticks<=rows[index-1].ticks || v.success<rows[index-1].success ||
            v.errors<rows[index-1].errors ||
            (v.success==rows[index-1].success && v.direction!=rows[index-1].direction))))reject();
        else {
            if(!index)owner=pid;
            rows[index]=v;
            __atomic_store_n(&count,index+1,__ATOMIC_RELEASE);
        }
        __atomic_store_n(&writing,0u,__ATOMIC_RELEASE);
    }
};
#if defined(TB321FU_ORIENTATION_LAYOUT_TEST)
// Full-screen metadata only. Keep the PID for every row across compositor starts.
struct Layout {
    static constexpr unsigned capacity=32;
    struct Row { unsigned ready,pid,v[14]; uint64_t ticks; };
    unsigned count,invalid;
    Row rows[capacity];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,uint64_t ticks,const Event *records,unsigned size){
        if(!p || n<7 || n>120)return;
        Reader r={p,p+n};
        if(!r.match("M2A_TBL"))return;
        unsigned opens=0,v[14]={};
        for(unsigned i=0;i<size;++i){
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(!pid || !ticks || opens!=1)return reject();
        for(unsigned &value:v)if(!r.match(" ") || !r.number(value) || value>1048576)return reject();
        while(r.p<r.end && !*r.p)++r.p;
        if(r.p!=r.end || v[0]<1 || v[0]>4 || v[1]>6 ||
           !((v[2]==1600 && v[3]==2560) || (v[2]==2560 && v[3]==1600)) ||
           v[4]>16384 || v[5]>16384 || v[9]>16384 || v[10]>16384 ||
           v[12]>255 || v[13]>255 || (v[0]==3 ? (v[9] || v[10]) : (!v[9] || !v[10])) ||
           (v[0]<3 && v[13]!=255) || (v[0]==4 && (v[2]!=2560 || v[4]!=1600 || v[5]!=2560 ||
            v[6]!=6400 || v[7]!=10240 || v[8]!=10240 || v[9]!=2560 || v[10]!=1600 ||
            v[11]!=80 || v[12] || (v[13]!=1 && v[13]!=3))))
            return reject();
        unsigned i=__atomic_load_n(&count,__ATOMIC_RELAXED);
        for(;;){
            if(i>=capacity)return reject();
            if(__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))break;
        }
        Row &row=rows[i]; row.pid=pid; row.ticks=ticks;
        for(unsigned j=0;j<14;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
#if defined(TB321FU_GPU_PATTERN_TEST)
struct Pattern {
    struct Row {unsigned ready,pid,v[12]; uint64_t ticks;};
    unsigned count,invalid;
    Row rows[6];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,uint64_t ticks,const Event *records,unsigned size) {
        if(!p || n<7)return;
        Reader r={p,p+n};
        if(!r.match("M2A_TPG"))return;
        if(n>120 || !pid || !ticks)return reject();
        unsigned opens=0,v[12]={};
        for(unsigned i=0;i<size;i++) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(opens!=1)return reject();
        for(unsigned &x:v)if(!r.match(" ") || !r.number(x) || x>4096000)return reject();
        while(r.p<r.end && !*r.p)++r.p;
        if(r.p!=r.end || v[0]>=6 || v[1]!=(v[0]%2?3:1) || v[8]>4096 || v[9]>1 ||
           !v[10] || !v[11] || v[10]>2000000 || v[11]>2000000)return reject();
        unsigned i=v[0];
        if(!__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return reject();
        Row &row=rows[i];row.pid=pid;row.ticks=ticks;
        for(unsigned j=0;j<12;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
#if defined(TB321FU_PHOTO_PIPELINE)
struct Photo {
    struct Row {unsigned ready,pid,v[7];};
    unsigned count,invalid;
    Row rows[4];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,const Event *records,unsigned size) {
        if(!p || n<7)return;
        Reader r={p,p+n};
        if(!r.match("M2A_TPH"))return;
        if(n>120 || !pid)return reject();
        unsigned opens=0,v[7]={};
        for(unsigned i=0;i<size;i++) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(opens!=1)return reject();
        for(unsigned &x:v)if(!r.match(" ") || !r.number(x))return reject();
        while(r.p<r.end && !*r.p)++r.p;
        constexpr unsigned codes[]={0,1,17,273};
        if(r.p!=r.end || v[0]>=4 || v[1]!=codes[v[0]] || v[2]>8 ||
           v[3]>1048576 || v[4]>1048576 || v[5]>128 || v[6]>1 ||
           (!v[2] && (!v[3] || !v[4] || !v[6])) || (v[2] && v[6]))return reject();
        unsigned i=v[0];
        if(!__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return reject();
        Row &row=rows[i];row.pid=pid;
        for(unsigned j=0;j<7;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
#if defined(TB321FU_PHOTO_DRAW)
struct Draw {
    struct Row {unsigned ready,pid,v[11];};
    unsigned count,invalid;
    Row rows[4];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,const Photo &photo) {
        if(!p || n<7)return;
        Reader r={p,p+n};
        if(!r.match("M2A_TPD"))return;
        if(n>120 || !pid)return reject();
        unsigned v[11]={};
        for(unsigned &x:v)if(!r.match(" ") || !r.number(x) || x>8192)return reject();
        while(r.p<r.end && !*r.p)++r.p;
        if(r.p!=r.end || v[0]>=4 || v[1]>13 || (!v[1] && v[2]))return reject();
        const auto &ref=photo.rows[v[0]];
        if(!__atomic_load_n(&ref.ready,__ATOMIC_ACQUIRE) || ref.pid!=pid ||
           ref.v[2]!=0 || ref.v[6]!=1)return reject();
        unsigned sum=0;
        for(unsigned i=3;i<11;i++)sum+=v[i];
        if(sum!=((v[1] && v[1]!=13)?0:4096))return reject();
        unsigned i=v[0];
        if(!__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return reject();
        Row &row=rows[i];row.pid=pid;
        for(unsigned j=0;j<11;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
#if defined(TB321FU_LAYER_TEST)
struct Layers {
    struct Row {unsigned ready,pid,v[15];uint64_t ticks;};
    unsigned count,invalid;
    Row rows[12];
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,uint64_t ticks,const Event *records,unsigned size) {
        if(!p || n<7)return;
        Reader r={p,p+n};
#if defined(TB321FU_LAYER_STORE)
        if(r.match("M2A_FAIL TB_ROT") || r.match("M2A_FAIL TB_STORE"))return reject();
#endif
        if(!r.match("M2A_TBE"))return;
        if(n>120 || !pid || !ticks)return reject();
        unsigned opens=0,v[15]={};
        for(unsigned i=0;i<size;i++) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(opens!=1)return reject();
        for(unsigned &x:v)if(!r.match(" ") || !r.number(x) || x>67108864)return reject();
        while(r.p<r.end && !*r.p)++r.p;
        bool store=false;
#if defined(TB321FU_LAYER_STORE)
        store=v[0]==4 && v[1]==564 && v[2]==2560 && v[3]==2560 && v[4]==564 &&
              v[5]==10240 && v[6]==2304 && v[7]==2304 && v[8]==5775360 && v[9]>=5898240 &&
              v[10]==5898240 && !v[11] && v[12]==80 && (v[13]==1 || v[13]==3) && v[14]==4;
#endif
        if(r.p!=r.end || v[0]<1 || (v[0]>3 && !store) || !v[8] || !v[9] || v[11]>=v[9] ||
           (v[9]!=5775360 && ((v[8]+4095u)&~4095u)!=5775360) || !v[14] || v[14]>16 ||
           v[13]>255 || (v[0]!=3 && !store && v[13]!=255))return reject();
        for(unsigned j=1;j<=4;++j)if(!v[j] || v[j]>16384)return reject();
        unsigned i=__atomic_load_n(&count,__ATOMIC_RELAXED);
        for(;;){
            if(i>=12)return reject();
            if(__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))break;
        }
        Row &row=rows[i];row.pid=pid;row.ticks=ticks;
        for(unsigned j=0;j<15;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
#if defined(TB321FU_NV12_SIZES)
struct Sizes {
    struct Row {unsigned ready,pid,v[11];};
    unsigned count,invalid;
    Row rows[24];
#if defined(TB321FU_NV12_BATCH)
    unsigned batches;
    Row batch[7];
#endif
    void reject(){__atomic_store_n(&invalid,1u,__ATOMIC_RELEASE);}
    void add(const char *p,unsigned n,unsigned pid,const Event *records,unsigned size) {
        if(!p || n<8)return;
        Reader r={p,p+n};
        if(r.match("M2A_FAIL TB_SIZE"))return reject();
#if defined(TB321FU_NV12_BATCH)
        const bool group=r.match("M2A_TBBATCH");
        if(!group && !r.match("M2A_TBSZ"))return;
#else
        if(!r.match("M2A_TBSZ"))return;
#endif
        if(!pid || n>120)return reject();
        unsigned v[11]={},opens=0;
        for(unsigned i=0;i<size;i++) {
            const Event &e=records[i];
            if(What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE))==What::Open &&
               e.pid==pid && e.board && e.count==167)++opens;
        }
        if(opens!=1)return reject();
#if defined(TB321FU_NV12_BATCH)
        if(group){
            for(unsigned k=0;k<4;++k)if(!r.match(" ") || !r.number(v[k]))return reject();
            while(r.p<r.end && !*r.p)++r.p;
            if(r.p!=r.end || v[0]>5 || (v[1] && !(v[0]==5 && v[1]==4)) || v[2]!=(v[0]==5?4u:8u) ||
               !v[3] || v[3]>250000 || __atomic_load_n(&count,__ATOMIC_ACQUIRE)!=v[0]*4)return reject();
            unsigned index=v[0]+v[1]/4;
            if(index && (!__atomic_load_n(&batch[index-1].ready,__ATOMIC_ACQUIRE) ||
                         batch[index-1].pid!=pid))return reject();
            if(!__atomic_compare_exchange_n(&batches,&index,index+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
                return reject();
            auto &row=batch[index];row.pid=pid;
            for(unsigned j=0;j<4;j++)row.v[j]=v[j];
            __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
            return;
        }
#endif
        for(unsigned &x:v)if(!r.match(" ") || !r.number(x))return reject();
        while(r.p<r.end && !*r.p)++r.p;
        constexpr unsigned w[]={320,640,1280,1920,2048,1600}, h[]={240,480,720,1080,1536,2560};
        if(r.p!=r.end || v[0]>=24 || v[1]!=w[v[0]/4] || v[2]!=h[v[0]/4])return reject();
#if defined(TB321FU_NV12_BATCH)
        unsigned groupIndex=v[0]/4+(v[0]>=22);
        if(!__atomic_load_n(&batch[groupIndex].ready,__ATOMIC_ACQUIRE) || batch[groupIndex].pid!=pid)return reject();
#endif
        for(unsigned j=3;j<11;j+=4) {
            if(!v[j] || !v[j+1] || v[j]>250000 || v[j+1]>250000 ||
               v[j+2]>2000000 || v[j+3]>2000000)return reject();
        }
        unsigned i=v[0];
        if(i && (!__atomic_load_n(&rows[i-1].ready,__ATOMIC_ACQUIRE) || rows[i-1].pid!=pid))return reject();
        if(!__atomic_compare_exchange_n(&count,&i,i+1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))return reject();
        Row &row=rows[i];row.pid=pid;
        for(unsigned j=0;j<11;++j)row.v[j]=v[j];
        __atomic_store_n(&row.ready,1u,__ATOMIC_RELEASE);
    }
};
#endif
struct Notes {
    static constexpr unsigned capacity=256;
    unsigned enabled,allocated,overflow;
    Event records[capacity];
    Costs costs;
#if defined(TB321FU_NV12_SIZES)
    Sizes sizes;
#endif
    Timer timer;
    OState ostate;
    OGate ogate;
    OCM ocm;
    OHook ohook;
    OrientationWatch watch;
#if defined(TB321FU_LAYER_TEST)
    Layers layers;
#endif
#if defined(TB321FU_PHOTO_PIPELINE)
    Photo photo;
#endif
#if defined(TB321FU_PHOTO_DRAW)
    Draw draw;
#endif
#if defined(TB321FU_ORIENTATION_LAYOUT_TEST)
    Layout layout;
#endif
#if defined(TB321FU_GPU_PATTERN_TEST)
    Pattern pattern;
#endif
    void add(const char *p,unsigned n,unsigned pid,uint64_t ticks=0) {
        if(!__atomic_load_n(&enabled,__ATOMIC_ACQUIRE))return;
        ostate.add(p,n,pid);
        ogate.add(p,n,pid);
        ocm.add(p,n,pid);
        ohook.add(p,n,pid);
        costs.add(p,n,pid);
        const unsigned count=__atomic_load_n(&allocated,__ATOMIC_ACQUIRE);
#if defined(TB321FU_ORIENTATION_LAYOUT_TEST)
        layout.add(p,n,pid,ticks,records,count<capacity?count:capacity);
#endif
#if defined(TB321FU_GPU_PATTERN_TEST)
        pattern.add(p,n,pid,ticks,records,count<capacity?count:capacity);
#endif
#if defined(TB321FU_NV12_SIZES)
        sizes.add(p,n,pid,records,count<capacity?count:capacity);
#endif
#if defined(TB321FU_PHOTO_PIPELINE)
        photo.add(p,n,pid,records,count<capacity?count:capacity);
#endif
#if defined(TB321FU_PHOTO_DRAW)
        draw.add(p,n,pid,photo);
#endif
#if defined(TB321FU_LAYER_TEST)
        layers.add(p,n,pid,ticks,records,count<capacity?count:capacity);
#endif
        timer.add(p,n,pid,records,count<capacity?count:capacity);
        watch.add(p,n,pid,ticks,records,count<capacity?count:capacity);
        Event event={};
        const What kind=parse(p,n,pid,event);
        if(kind==What::Skip)return;
        unsigned i=__atomic_load_n(&allocated,__ATOMIC_RELAXED);
        for(;;) {
            if(i>=capacity){__atomic_store_n(&overflow,1u,__ATOMIC_RELEASE);return;}
            if(__atomic_compare_exchange_n(&allocated,&i,i+1,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))break;
        }
        Event &e=records[i];
        e.pid=event.pid;e.count=event.count;e.board=event.board;e.w=event.w;e.h=event.h;
        e.src=event.src;e.pitch=event.pitch;e.bytes=event.bytes;
#if defined(TB321FU_APP_CLIENTS)
        e.program=event.program;
#endif
        __atomic_store_n(&e.ready,unsigned(kind),__ATOMIC_RELEASE);
    }
    bool costSource()const{
        const unsigned pid=__atomic_load_n(&costs.owner,__ATOMIC_ACQUIRE);
        const unsigned n=__atomic_load_n(&allocated,__ATOMIC_ACQUIRE);
        bool opened=false,pixels=false;
        for(unsigned i=0;i<n && i<capacity;i++){
            const auto &e=records[i];
            const auto kind=What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE));
            if(kind==What::Skip || !pid || e.pid!=pid)continue;
            if(kind==What::Open && e.count==167)opened=true;
            if(kind==What::Pixels && e.w==3416 && e.h==3416 && e.src==19267584 &&
               e.pitch==13824 && e.bytes==50331648)pixels=true;
        }
        return opened && pixels && !__atomic_load_n(&costs.invalid,__ATOMIC_ACQUIRE);
    }
    Summary read() const {
        Summary out={};
        const unsigned n=__atomic_load_n(&allocated,__ATOMIC_ACQUIRE);
        for(unsigned i=0;i<n && i<capacity;++i) {
            const Event &e=records[i];
            const What kind=What(__atomic_load_n(&e.ready,__ATOMIC_ACQUIRE));
            if(kind==What::Open) {
                if(!out.opens)out.pack=e.count;
                if(!e.count || e.count!=out.pack)++out.errors;
                ++out.opens;out.board+=e.board;
#if defined(TB321FU_APP_CLIENTS)
                out.clients.opening(records,i);
#endif
            } else if(kind==What::Pixels) {
                if(!out.pixels) {
                    out.width=e.w;out.height=e.h;out.source=e.src;out.pitch=e.pitch;out.bytes=e.bytes;
                }
                ++out.pixels;
            } else if(kind==What::Hits) {
                unsigned best=0;
                for(unsigned j=0;j<i;++j) {
                    const Event &prev=records[j];
                    const What type=What(__atomic_load_n(&prev.ready,__ATOMIC_ACQUIRE));
                    if(type==What::Hits && prev.pid==e.pid && best<prev.count)best=prev.count;
#if defined(TB321FU_APP_CLIENTS)
                    if(type==What::Open && prev.pid==e.pid && e.count)out.clients.hit(prev);
#endif
                }
                if(e.count>best)out.hits+=e.count-best;
            } else if(kind==What::Skip)++out.incomplete;
            else ++out.errors;
        }
        if(__atomic_load_n(&overflow,__ATOMIC_ACQUIRE) ||
           n!=__atomic_load_n(&allocated,__ATOMIC_ACQUIRE))++out.incomplete;
        return out;
    }
};
}
