#if defined(TB321FU_POSTER_STATS) && TB321FU_POSTER_STATS == 1
extern "C" void tb321fu_poster_event(unsigned,unsigned,unsigned);
static_assert(NativeAdrenoMethodQuery==1 && NativeAdrenoMethodBoAlloc==2 && NativeAdrenoMethodBoMap==3 &&
              NativeAdrenoMethodSubmit==5 && NativeAdrenoMethodWaitFence==6 && NativeAdrenoMethodCreateQueue==11 &&
              NativeAdrenoMethodBoCpuMap==13 && NativeAdrenoMethodGetDeviceInfo==15 && NativeAdrenoMethodBoImport==16 &&
              NativeAdrenoMethodSubmitManifest==19,"review measured ABI methods");
static inline bool tb321fu_is_poster(const char *name,int pid){
    return pid>0 && name[0]=='A' && !strcmp(name,"AegirPoster");
}
static inline void tb321fu_poster_method(unsigned pid,unsigned method,IOReturn status){
    if(method>20 || !method)return;
    if(status!=kIOReturnSuccess){
        const unsigned reason=(status==kIOReturnTimeout || status==kIOReturnBusy)?1u:
            (status==kIOReturnNoMemory || status==kIOReturnNoResources)?2u:
            status==kIOReturnNotReady?3u:status==kIOReturnUnsupported?4u:5u;
        tb321fu_poster_event(pid,4u,method|(reason<<8));
        return;
    }
    switch(method){
    case NativeAdrenoMethodQuery:case NativeAdrenoMethodGetDeviceInfo:
    case NativeAdrenoMethodBoAlloc:case NativeAdrenoMethodBoMap:
    case NativeAdrenoMethodBoCpuMap:case NativeAdrenoMethodBoImport:
    case NativeAdrenoMethodCreateQueue:case NativeAdrenoMethodSubmit:case NativeAdrenoMethodSubmitManifest:
    case NativeAdrenoMethodWaitFence:
        tb321fu_poster_event(pid,3u,method);break;
    default:break;
    }
}
static inline void tb321fu_poster_mark(unsigned pid,const char *copied){
    // Existing, zero-terminated, fixed 120-byte diagnostic buffer only.
    // Restrict comparisons to fixed prefixes, never parse any trailing fields.
    if(!strncmp(copied,"M2A_OPEN prog=AegirPoster port=",sizeof("M2A_OPEN prog=AegirPoster port=")-1))
        tb321fu_poster_event(pid,6u,0u);
    else if(!strncmp(copied,"M2A_CACHE_DIR pid=",sizeof("M2A_CACHE_DIR pid=")-1))
        tb321fu_poster_event(pid,7u,0u);
    else if(!strncmp(copied,"M2A_PERF pid=",sizeof("M2A_PERF pid=")-1))
        tb321fu_poster_event(pid,8u,0u);
    else if(!strncmp(copied,"M2A_FAIL ",sizeof("M2A_FAIL ")-1))
        tb321fu_poster_event(pid,9u,0u);
    else if(!strncmp(copied,"M2A_MISS ",sizeof("M2A_MISS ")-1))
        tb321fu_poster_event(pid,9u,1u);
    else if(!strncmp(copied,"M2A_OOM ",sizeof("M2A_OOM ")-1))
        tb321fu_poster_event(pid,9u,2u);
    else if(!strncmp(copied,"M2A_CERR ",sizeof("M2A_CERR ")-1) ||
            !strncmp(copied,"M2A_CERR_CACHED ",sizeof("M2A_CERR_CACHED ")-1))
        tb321fu_poster_event(pid,9u,3u);
}
#endif
