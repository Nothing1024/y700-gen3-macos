// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keyboard/consumer/digitizer reports through the selected IOHIDDevice interface.
// Source-interface compilation does not qualify a target family's binary ABI.
#if defined(__arm64e__) && !(defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API)
#error "The original HID ABI path is arm64 iOS 17 only; use the source API build for arm64e."
#endif
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <IOKit/hid/IOHIDDevice.h>
#else
#include "OriginalHidDeviceABI.h"
#endif
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#ifdef NT01_STK_ALS
#include <IOKit/IOCatalogue.h>
#include <libkern/c++/OSOrderedSet.h>
#include <libkern/c++/OSUnserialize.h>
#include <sys/proc.h>
extern "C" int nt01_als_ready() __attribute__((weak_import));
extern "C" int nt01_cover_closed() __attribute__((weak_import));
#endif
#include <IOKit/IOTimerEventSource.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSIterator.h>
#include <pexpert/pexpert.h>
#include "Nt01SensorValue.h"
#include "Nt01AlsDescriptor.h"
extern "C" int nt01_sensor_snapshot(unsigned,unsigned *,uint32_t [3],uint64_t *) __attribute__((weak_import));
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#endif
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
extern "C" void native_hid_input_observed(unsigned,int);
extern "C" void native_hid_live_checkpoint(IOService *);
extern "C" bool native_hid_input_requested(void);
extern "C" void native_touch_set_sink(void (*)(void *), void *) __attribute__((weak_import));
// Optional hardware buttons fed by the board button driver: a mask of report 2 bits, sent on every change.
extern "C" void native_buttons_set_sink(void (*)(void *, uint32_t), void *) __attribute__((weak_import));
// Optional touch digitizer fed by the board touch probe (kits/sheng/TouchProbe.cpp): finger set published with a seqlock.
extern "C" {
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
}
// Keyboard Application collection ensures the original generic keyboard
// personality can match. Report 2 carries the Consumer buttons, bit 0 Menu (Home),
// bit 1 Power, bit 2 Volume Increment, bit 3 Volume Decrement, bit 4 Mute. Report 1 is an
// ordinary boot keyboard report.
static const unsigned char descriptor[] __attribute__((section("__DATA_CONST,__const"))) = {
    0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,
    0x05,0x07,0x19,0xe0,0x29,0xe7,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x08,0x81,0x02,
    0x75,0x08,0x95,0x01,0x81,0x03,
    0x19,0x00,0x29,0x65,0x15,0x00,0x25,0x65,
    0x75,0x08,0x95,0x06,0x81,0x00,
    0x85,0x02,0x05,0x0c,0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x09,0xe2,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x05,0x81,0x02,
    0x75,0x03,0x95,0x01,0x81,0x03,0xc0
};
// iPadOS 18 (nt01-ipados18): the standalone hardware-buttons device (buttonsOnly) publishes ONLY a Consumer Control application
// collection, like Apple's own button services. A Generic Desktop/Keyboard collection makes backboardd/UIKit treat the device as an
// attached hardware keyboard (no software keyboard in Spotlight, keyboard focus engine active on every view move: measured as
// _UIFocusTreeLock / _UIFocusEnvironmentParentEnvironment in SpringBoard stalls, run 0x6ba90085). Report 1 is never sent, report 2
// keeps its id and bit layout, so buttonsAction/tick are unchanged. Boot argument nt01-hid-kbd=1 restores the keyboard collection.
static const unsigned char consumerDescriptor[] __attribute__((section("__DATA_CONST,__const"))) = {
    0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,
    0x09,0x40,0x09,0x30,0x09,0xe9,0x09,0xea,0x09,0xe2,0x15,0x00,0x25,0x01,
    0x75,0x01,0x95,0x05,0x81,0x02,
    0x75,0x03,0x95,0x01,0x81,0x03,0xc0
};
static bool buttonsKeyboardCollection() {
    static int cached=-1;
    if(cached<0){unsigned v=0;cached=(PE_parse_boot_argn("nt01-hid-kbd",&v,sizeof v) && v!=0)?1:0;}
    return cached==1;
}
// Report 3: ten-finger Touch Screen collection (Tip Switch, Touch Valid, Contact Identifier, X, Y per finger, then Contact Count).
// Touch Valid (0x47) is the finger confidence: IOHIDEventDriver turns a finger transducer whose value is 0 into a hand (palm), which
// multi-finger and system edge gestures ignore, so every finger, down or lifting, sends 1.
// Coordinates are normalised to 0..32767 on both axes by the producer.
#define FINGER_DESC \
    0x09,0x22,0xa1,0x02, 0x09,0x42,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02, 0x09,0x47,0x81,0x02, 0x75,0x06,0x95,0x01,0x81,0x03, \
    0x09,0x51,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02, \
    0x05,0x01,0x09,0x30,0x15,0x00,0x26,0xff,0x7f,0x75,0x10,0x95,0x01,0x81,0x02, 0x09,0x31,0x81,0x02, 0x05,0x0d, 0xc0,
static const unsigned char touchDescriptor[] __attribute__((section("__DATA_CONST,__const"))) = {
    0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,0x03,
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC FINGER_DESC
    0x09,0x54,0x75,0x08,0x95,0x01,0x15,0x00,0x26,0xff,0x00,0x81,0x02,0xc0
};
#define TOUCH_FINGERS 10
// Edge contacts (int-163). A contact that starts within ~3 mm of a panel edge carries kIOHIDDigitizerEventFromEdgeTip (0x800) in its
// finger events' event mask for its whole life, as Apple's multitouch stack reports it (MultitouchHID). UIKit derives UITouch's edge
// type from that bit alone (_UIEventHIDTouchEdgeTypeForHIDEvent: 0x800/0x1000/0x2000/0x40000 -> 1..4), and every screen-edge
// recognizer of SpringBoard fails at once on edge type 0: int-162 logged edge=0 for touches starting 2 pt above the bottom edge and
// SBHomeGesturePanGestureRecognizer / SBFluidSwitcherScreenEdgePanGestureRecognizer going 0->5, so no home or switcher gesture.
// The original IOHIDEventDriver (IOHIDFamily-2031.120.4) never sets the bit. Its dispatchEvent (IOHIDEventService slot 198, the slot
// 37 of IOHIDFamily's indirect calls use) is wrapped for this device's driver only, in a copy of its vtable; the wrapper adds the bit
// to the finger children of each digitizer collection and calls the original. IOHIDEvent virtuals of that version: getType 18,
// getIntegerValue 23, setIntegerValue 24, getFixedValue 25 (setIntegerValue/getIntegerValue at +0xc0/+0xb8 in the driver's own
// calls); _children at +24 (IOHIDEvent.h; appendChild stores into it and free releases it). _parent is never set (appendChild only
// stores the child, int-163 skipped every finger by comparing it), so each child is an IOHIDEvent by its class instead.
namespace edge {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API && !__has_feature(ptrauth_calls)
// Source-only bring-up without pointer authentication emits ordinary digitizer reports: a copied vtable of another family's ABI is never used.
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
extern "C" {volatile uint32_t native_touch_edge_stats[4];} // installed stays zero
static void install(IORegistryEntry *) {}
#else
enum {kSlots=256,kDispatch=198,kGetType=18,kGetInteger=23,kSetInteger=24,kGetFixed=25,kContacts=256};
enum : uint32_t {kDigitizer=11,kX=0xB0000,kY=0xB0001,kIndex=0xB0005,kMask=0xB0007,kTouch=0xB0009,kMaskTouch=2,kFromEdgeTip=0x800};
// 48 panel pixels of TB321FU CSOT NT36523N 1600 x 2560, in the driver's normalised IOFixed coordinates.
static const int32_t kEdgeX=48*65536/1600,kEdgeY=48*65536/2560;
#if __has_feature(ptrauth_calls)
static void (*originalDispatch)(IOService *,OSObject *,IOOptionBits);
#else
static uintptr_t originalDispatch;
#endif
static bool fromEdge[kContacts];
extern "C" {volatile uint32_t native_touch_edge_stats[4];}   // [0] installed, [1] contacts begun, [2] of them at an edge, [3] skipped events
// [0] reports with two or more fingers down, [1] the most fingers down in one report, [2] tip-up entries sent for vanished fingers
extern "C" {volatile uint32_t native_touch_hid_multi[3];}
#if __has_feature(ptrauth_calls)
// arm64e (iPadOS 27): an object's vtable pointer is signed with the DA key (address of the object, discriminator 0xcda1 of OSMetaClassBase),
// each slot with the IA key (address of the slot, the discriminator of the virtual function). IOHIDFamily-2238.120.5 keeps the slot numbers
// above; the discriminators are those of 24A446's vtables.
enum : uint16_t {kDivDispatch=0x1134,kDivGetType=0x8758,kDivGetInteger=0x02c5,kDivSetInteger=0x130e,kDivGetFixed=0xf637,kVptrDiscriminator=0xcda1};
static void **vtableOf(void *object) {
    return reinterpret_cast<void **>(ptrauth_auth_data(*reinterpret_cast<void **>(object),ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(object,kVptrDiscriminator)));
}
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t diversity,A... args) {
    void **entry=vtableOf(object)+slot;
    void *function=ptrauth_auth_and_resign(*entry,ptrauth_key_function_pointer,ptrauth_blend_discriminator(entry,diversity),
        ptrauth_key_function_pointer,0);
    return reinterpret_cast<R (*)(void *,A...)>(function)(object,args...);
}
#else
template <typename R,typename... A> static R call(void *object,unsigned slot,uint16_t,A... args) {
    return reinterpret_cast<R (*)(void *,A...)>((*reinterpret_cast<uintptr_t **>(object))[slot])(object,args...);
}
enum : uint16_t {kDivDispatch=0,kDivGetType=0,kDivGetInteger=0,kDivSetInteger=0,kDivGetFixed=0};
#endif
// One finger event; true when it now carries the bit.
static bool mark(void *child) {
    if(call<uint32_t,IOOptionBits>(child,kGetType,kDivGetType,0)!=kDigitizer)return false;   // the scan-time vendor child
    const uint32_t index=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kIndex,0);
    if(index>=kContacts) {native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;return false;}
    const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kMask,0);
    const bool touch=call<int32_t,uint32_t,IOOptionBits>(child,kGetInteger,kDivGetInteger,kTouch,0)!=0;
    if((mask&kMaskTouch) && touch) {   // the contact begins: its position now decides
        const int32_t x=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kX,0),y=call<int32_t,uint32_t,IOOptionBits>(child,kGetFixed,kDivGetFixed,kY,0);
        fromEdge[index]=x<kEdgeX || x>65536-kEdgeX || y<kEdgeY || y>65536-kEdgeY;
        native_touch_edge_stats[1]=native_touch_edge_stats[1]+1;
        if(fromEdge[index])native_touch_edge_stats[2]=native_touch_edge_stats[2]+1;
    }
    const bool edged=fromEdge[index];
    if(edged)call<void,uint32_t,int32_t,IOOptionBits>(child,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
    if(!touch && (mask&kMaskTouch))fromEdge[index]=false;   // the lift keeps the bit; the next contact with this index starts fresh
    return edged;
}
static void dispatch(IOService *self,OSObject *event,IOOptionBits options) {
    if(event && call<uint32_t,IOOptionBits>(event,kGetType,kDivGetType,0)==kDigitizer) {
        OSArray *children=*reinterpret_cast<OSArray **>(reinterpret_cast<uint8_t *>(event)+24);
        if(children && OSDynamicCast(OSArray,children) && children->getCount()) {
            // A collection (the driver's touch-screen dispatch): its mask is the union of its fingers', so it takes the bit as well.
            bool any=false;
            for(unsigned i=0;i<children->getCount();++i) {
                OSObject *child=children->getObject(i);
                if(child && child->metaCast("IOHIDEvent"))any|=mark(child);
                else native_touch_edge_stats[3]=native_touch_edge_stats[3]+1;
            }
            if(any) {
                const uint32_t mask=(uint32_t)call<int32_t,uint32_t,IOOptionBits>(event,kGetInteger,kDivGetInteger,kMask,0);
                call<void,uint32_t,int32_t,IOOptionBits>(event,kSetInteger,kDivSetInteger,kMask,(int32_t)(mask|kFromEdgeTip),0);
            }
        } else if(!children) mark(event);   // one transducer dispatched on its own
    }
#if __has_feature(ptrauth_calls)
    originalDispatch(self,event,options);
#else
    reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(originalDispatch)(self,event,options);
#endif
}
// This device's own event driver gets the wrapped copy; any other driver keeps the original table.
#if __has_feature(ptrauth_calls)
// The copy's slots are signed for their new addresses, each with its own discriminator. Those are Apple's: the diversity of each slot's
// authenticated fixup in 24A446's kernelcache (IOHIDEventDriver's vtable, 220 slots, IOHIDFamily-2238.120.5; ipsw kernel cpp --methods).
// They are not searched for: a kernel pointer's PAC has about 24 bits, so among 65536 discriminators a slot often has a second one whose
// signature for the old address is the same, and the first match found was then wrong for the copy (slot 214, 0xcca1: a PAC failure in
// IOHIDFamily and dead touch, untagged-31ec7a92ba). Every slot is checked against the original table before the copy is used; a table that
// is not this one (another OS build) is left alone. [0] the outcome (1 another class, 2 a slot that did not check out, 3 installed), [1]
// the number of slots copied (0 = not installed), [2] the first slot that did not check out (kSlots: none).
extern "C" {volatile uint32_t native_touch_edge_install[3];}
static const uint16_t kSlotDiversity[]={
    0x3771,0x56b7,0xbaa2,0x3607,0x2e4a,0x3a87,0x89a9,0xfffc,0xfc74,0x5635,0xbe60,0x32e5,
    0x9209,0x4a6a,0xedc5,0x5c68,0x6a10,0x7a2a,0xaf75,0x137e,0x0655,0x43aa,0x12e9,0x4578,
    0x4275,0xff53,0x1814,0x122e,0x13f6,0x1d35,0xacb1,0x7eb0,0x1262,0x82eb,0x164e,0x37a5,
    0xb659,0x6c51,0xa20f,0xb3b6,0x6bcb,0x5a20,0x5062,0x00d7,0x7c85,0x8a26,0x3539,0x688b,
    0x1e60,0x1955,0x0689,0xc256,0xa383,0xf021,0x1f0a,0xb4bb,0x8ffc,0xb5b9,0x8764,0x5d96,
    0x80d9,0x0c9c,0x5d0a,0xcbcc,0x617d,0x848a,0x2312,0x3540,0xc257,0x3025,0x9fc2,0x5038,
    0xc666,0x6cc3,0x550c,0xa19a,0xa51b,0x4577,0x573c,0x1a4e,0x6c3d,0xb049,0xc4b2,0xc90d,
    0x7d59,0x4897,0x3c68,0xb085,0x4529,0x639f,0xccfb,0x55eb,0xe933,0xaec3,0x5ec5,0x5219,
    0xc6b2,0x8a43,0x4a20,0xd9f2,0x981a,0xa27f,0xc4f9,0x6b87,0x60a1,0x7e78,0x36aa,0x86ef,
    0x9be9,0x7318,0x93b7,0x638e,0x61a6,0x9175,0x136b,0xdb58,0x4a31,0x0988,0x5393,0xabe0,
    0x0ad9,0x6c99,0xd52d,0xe213,0x308f,0xd78d,0x3a1d,0xa390,0x240b,0x1b89,0x8d3c,0x2652,
    0x7f14,0x0759,0x63c4,0x800f,0x9cc2,0x02ac,0x785f,0xcc6b,0x82cd,0x808e,0x37ce,0xa4c7,
    0xe8de,0xa343,0x4bc0,0xf8a6,0xac7f,0x7974,0xea1b,0x4b35,0x9eb4,0x595a,0x5b2b,0x699e,
    0x2b52,0xf40e,0x0ddb,0x0f88,0x8700,0x36c3,0x058e,0xf16e,0x3a71,0xda1e,0x10b6,0x8654,
    0x96c3,0x4cb5,0x19b8,0x6518,0x5717,0xd2bf,0x09fa,0xad91,0xd335,0x4902,0xae57,0xaad9,
    0x5299,0xe604,0x8660,0x0189,0xc3de,0x41f6,0x5c1e,0xb54e,0xef25,0x4bdd,0xefa8,0x9835,
    0xae71,0x67cf,0xa85e,0x7b4f,0x4abb,0xc0d0,0x1134,0x7eca,0xf128,0xc748,0xa49a,0xde1d,
    0x90ba,0xea29,0xce88,0xc62d,0x0078,0x0dce,0x454b,0xc58b,0xe23b,0x2684,0xcca1,0xfe11,
    0x69fc,0xaaca,0x6518,0x7547,
};
static constexpr unsigned kDriverSlots=sizeof(kSlotDiversity)/sizeof(kSlotDiversity[0]);
static_assert(kDriverSlots>kDispatch && kDriverSlots<=kSlots,"the dispatch slot lies in the table");
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    if(kSlotDiversity[kDispatch]!=kDivDispatch)return;
    // The table fits these classes only, each checked in 24A446's kernelcache to have exactly these 220 slots with these discriminators:
    // IOHIDEventDriver, and AppleUserHIDEventService, its subclass that drives this device (the user-space HID driver's service). Any
    // other subclass may have slots past the table, which a copy of this size would lose.
    const OSMetaClass *meta=driver->getMetaClass();
    const char *name=meta?meta->getClassName():nullptr;
    if(!name || (strcmp(name,"IOHIDEventDriver") && strcmp(name,"AppleUserHIDEventService"))) {native_touch_edge_install[0]=1;return;}
    void **table=vtableOf(driver);
    void **copy=static_cast<void **>(IOMalloc(kDriverSlots*sizeof(void *)));
    if(!copy)return;
    unsigned copied=0;
    native_touch_edge_install[2]=kSlots;
    for(unsigned i=0;i<kDriverSlots;++i) {
        void *entry=table[i];
        void *function=entry?ptrauth_strip(entry,ptrauth_key_function_pointer):nullptr;
        if(!entry || ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,
               ptrauth_blend_discriminator(&table[i],kSlotDiversity[i]))!=entry) {
            native_touch_edge_install[2]=i;copied=0;break;
        }
        if(i==kDispatch) {
            originalDispatch=reinterpret_cast<void (*)(IOService *,OSObject *,IOOptionBits)>(
                ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,0));
            function=ptrauth_strip(reinterpret_cast<void *>(&dispatch),ptrauth_key_function_pointer);
        }
        copy[i]=ptrauth_sign_unauthenticated(function,ptrauth_key_function_pointer,ptrauth_blend_discriminator(&copy[i],kSlotDiversity[i]));
        copied=i+1;
    }
    native_touch_edge_install[1]=copied;
    if(copied!=kDriverSlots || !originalDispatch) {
        native_touch_edge_install[0]=2;originalDispatch=nullptr;IOFree(copy,kDriverSlots*sizeof(void *));return;
    }
    native_touch_edge_install[0]=3;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<void **>(driver)=ptrauth_sign_unauthenticated(copy,ptrauth_key_process_independent_data,
        ptrauth_blend_discriminator(driver,kVptrDiscriminator));
    native_touch_edge_stats[0]=1;
}
#else
static void install(IORegistryEntry *driver) {
    if(originalDispatch || !driver)return;
    uintptr_t *table=*reinterpret_cast<uintptr_t **>(driver);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,table,kSlots*sizeof(uintptr_t));
    originalDispatch=copy[kDispatch];copy[kDispatch]=(uintptr_t)&dispatch;
    __asm__ volatile("dmb ish":::"memory");
    *reinterpret_cast<uintptr_t **>(driver)=copy;
    native_touch_edge_stats[0]=1;
}
#endif
#endif
}  // namespace edge
class NativeHidInput : public IOHIDDevice {
    OSDeclareDefaultStructors(NativeHidInput)
    IOWorkLoop *inputLoop=nullptr;
    IOTimerEventSource *timer=nullptr;
    int sensorIndex=-1;
    unsigned sensorGeneration=0;
#ifdef NT01_STK_ALS
    unsigned loggedReadKinds=0;
    bool loggedAlsConfig=false;
    // Commit mode and interval together. The timer adopts a change at its next firing.
    unsigned alsConfig=(nt01AlsDefaultIntervalMs<<1)|1;
    unsigned alsState() const { return __atomic_load_n(&alsConfig,__ATOMIC_ACQUIRE); }
    bool alsEnabled() const { return (alsState()&1)!=0; }
    void logAlsRead(unsigned kind,int32_t raw,uint64_t ticks) {
        if (__atomic_fetch_or(&loggedReadKinds,kind,__ATOMIC_RELAXED)&kind) return;
        char process[32]={};proc_selfname(process,sizeof process);
        static const char format[] __attribute__((section("__DATA_CONST,__const"))) =
            "NT01_ALS_READ report=%u value=%d dsp_ticks=%llu proc=%s\n";
        IOLog(format,kind,raw,ticks,process);
    }
#endif
    static constexpr uint8_t sensorUsage[]={0x41,0x73,0x76,0x83};
    static constexpr uint16_t sensorData[]={0x04d1,0x0453,0x0457,0x0485};
    static const char *sensorName(unsigned i) {
        static const char names[][24] __attribute__((section("__DATA_CONST,__const"))) = {
            "STK3A8x ALS","ICM4x6xx Accelerometer","ICM4x6xx Gyroscope","AK0991x Magnetometer","AH1898 Smart Cover"};
        return names[i];
    }
#ifdef NT01_STK_ALS
    static constexpr int coverIndex=4;
    int reportedCover=-1;
    static constexpr uint8_t coverDescriptor[] __attribute__((section("__DATA_CONST,__const"))) = {
        6,0x00,0xff,9,0x29,0xa1,1, 6,0x09,0xff,9,1,
        0x15,0,0x25,1,0x75,1,0x95,1,0x81,2, 0x75,7,0x95,1,0x81,3,0xc0
    };
    static bool installCoverMatch() {
        // IOHIDEventDriver maps the single mechanical input to a keyboard-type
        // lid event and implements CopyEvent for backboardd's initial probe.
        static const char xml[] __attribute__((section("__DATA_CONST,__const"))) =
            "<array><dict><key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
            "<key>IOProviderClass</key><string>IOHIDInterface</string><key>IOClass</key><string>IOHIDEventDriver</string>"
            "<key>PrimaryUsagePage</key><integer>65280</integer><key>PrimaryUsage</key><integer>41</integer>"
            "<key>HIDDefaultBehavior</key><string></string><key>BlessedUsagePairs</key><array><dict>"
            "<key>BlessedUsagePage</key><integer>65289</integer><key>BlessedUsage</key><integer>1</integer>"
            "</dict></array><key>IOParentMatch</key><dict><key>IOProviderClass</key><string>NativeHidInput</string>"
            "<key>IOPropertyMatch</key><dict><key>Product</key><string>AH1898 Smart Cover</string>"
            "<key>Transport</key><string>GPIO</string></dict></dict></dict></array>";
        auto *matches=OSDynamicCast(OSArray,OSUnserializeXML(xml));
        bool ok=gIOCatalogue && matches && gIOCatalogue->addDrivers(matches,false);
        OSSafeReleaseNULL(matches);return ok;
    }
    void sendCoverReport() {
        int closed=nt01_cover_closed();
        if (closed<0 || closed==reportedCover) return;
        if (!eventDriverFound) eventDriverFound=hasEventDriver(this,3);
        if (!eventDriverFound) return;
        uint8_t value=closed;
        auto *buffer=IOBufferMemoryDescriptor::withBytes(&value,sizeof value,kIODirectionNone);
        if (!buffer) return;
        IOReturn result=submitReport(buffer);
        buffer->release();
        if (result==kIOReturnSuccess) {
            reportedCover=closed;
            static const char format[] __attribute__((section("__DATA_CONST,__const"))) =
                "NT01_COVER_HID driver=IOHIDEventDriver usage=ff09/1 closed=%d\n";
            IOLog(format,closed);
        }
    }
    static bool installAlsMatch() {
        static const char queryXml[] __attribute__((section("__DATA_CONST,__const"))) =
            "<dict><key>CFBundleIdentifier</key><string>com.apple.driver.AppleHIDALSService</string>"
            "<key>IOClass</key><string>AppleUSBALSService</string><key>VendorID</key><integer>1452</integer></dict>";
        static const char parentXml[] __attribute__((section("__DATA_CONST,__const"))) =
            "<dict><key>IOProviderClass</key><string>NativeHidInput</string>"
            "<key>IOPropertyMatch</key><dict><key>Product</key><string>STK3A8x ALS</string>"
            "<key>Transport</key><string>SSC</string></dict></dict>";
        if (!gIOCatalogue) return false;
        auto *query=OSDynamicCast(OSDictionary,OSUnserializeXML(queryXml));
        if (!query) return false;
        SInt32 generation=0;
        auto *matches=gIOCatalogue->findDrivers(query,&generation);
        query->release();
        auto *original=matches && matches->getCount()==1 ?
            OSDynamicCast(OSDictionary,matches->getFirstObject()) : nullptr;
        auto *personality=original?OSDictionary::withDictionary(original):nullptr;
        OSSafeReleaseNULL(matches);
        if (!personality) return false;
        personality->removeObject("VendorID");
        auto *parent=OSDynamicCast(OSDictionary,OSUnserializeXML(parentXml));
        auto *array=OSArray::withCapacity(1);
        // The stock Display 0 controller uses this STK as its main-panel ALS.
        auto *placement=OSNumber::withNumber(1,32);
        bool ok=parent && array && placement && personality->setObject("Placement",placement) &&
                personality->setObject("IOParentMatch",parent) &&
                array->setObject(personality) && gIOCatalogue->addDrivers(array,false);
        OSSafeReleaseNULL(placement);OSSafeReleaseNULL(parent);OSSafeReleaseNULL(array);personality->release();
        return ok;
    }
#endif
    static void discoverSensors(IOService *provider) {
        if (!nt01_sensor_snapshot || !provider) return;
        static unsigned busy, registered;
        if (__atomic_exchange_n(&busy,1,__ATOMIC_ACQUIRE)) return;
#ifdef NT01_STK_ALS
        static bool alsMatchReady;
        if (!alsMatchReady) {
            alsMatchReady=installAlsMatch();
            static bool logged;
            if (!logged || alsMatchReady) {
                static const char format[] __attribute__((section("__DATA_CONST,__const"))) =
                    "NT01_ALS_MATCH catalogue=%u\n";
                IOLog(format,(unsigned)alsMatchReady);logged=true;
            }
        }
#endif
        unsigned streams=4;
#ifdef NT01_STK_ALS
        static bool coverReady;
        if (nt01_cover_closed && nt01_cover_closed()>=0) {
            if (!coverReady) coverReady=installCoverMatch();
            if (coverReady) streams=coverIndex+1;
        }
#endif
        for (unsigned i=0;i<streams;++i) {
#ifdef NT01_STK_ALS
            if (!i && !alsMatchReady) continue;
#endif
            unsigned gen=0;uint32_t values[3];uint64_t ticks;
            if ((registered&(1u<<i)) || (i<4 && !nt01_sensor_snapshot(i,&gen,values,&ticks))) continue;
            auto *d=new NativeHidInput;
            if (!d) continue;
            d->sensorIndex=i;
            bool attached=d->init() && d->attach(provider);
            if (attached && d->start(provider)) registered|=1u<<i;
            else {if(attached)d->detach(provider);d->release();}
        }
        __atomic_store_n(&busy,0,__ATOMIC_RELEASE);
    }
    IOReturn sensorDescriptor(IOMemoryDescriptor **out) const {
#ifdef NT01_STK_ALS
        if (sensorIndex==coverIndex) {
            *out=IOBufferMemoryDescriptor::withBytes(coverDescriptor,sizeof coverDescriptor,kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
#endif
        if (!sensorIndex) {
            // Light illuminance in millilux. The ALS plug-in scales logical to
            // physical range before applying the decimal exponent.
            *out=IOBufferMemoryDescriptor::withBytes(nt01AlsDescriptor,sizeof nt01AlsDescriptor,kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
        // HID Sensors page, one application collection, signed 32-bit fields,
        // decimal exponent -3. Each endpoint has a single unnumbered report.
        const unsigned n=3;
        const uint8_t prefix[]={5,0x20,9,sensorUsage[sensorIndex],0xa1,1,
            0x17,1,0,0,0x80,0x27,0xff,0xff,0xff,0x7f,0x55,0x0d,0x75,32,0x95,uint8_t(n)};
        uint8_t descriptor[40];
        memcpy(descriptor,prefix,sizeof prefix);
        unsigned end=sizeof prefix;
        for (unsigned i=0;i<n;++i) {
            uint16_t usage=sensorData[sensorIndex]+i;
            descriptor[end++]=10;descriptor[end++]=uint8_t(usage);descriptor[end++]=uint8_t(usage>>8);
        }
        descriptor[end++]=0x81;descriptor[end++]=2;descriptor[end++]=0xc0;
        *out=IOBufferMemoryDescriptor::withBytes(descriptor,end,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    void sendSensorReport() {
#ifdef NT01_STK_ALS
        if (!sensorIndex && !alsEnabled()) return;
        if (!sensorIndex && !eventDriverFound) {
            auto *driver=eventDriver(this,3,"AppleUSBALSService");
            if (!driver) return;
            eventDriverFound=true;
            static const char attached[] __attribute__((section("__DATA_CONST,__const"))) =
                "NT01_ALS_MATCH attached=AppleUSBALSService\n";
            IOLog(attached);
        }
#endif
        uint32_t values[3];uint64_t ticks;unsigned gen=sensorGeneration;
        if (!nt01_sensor_snapshot || !nt01_sensor_snapshot(sensorIndex,&gen,values,&ticks)) return;
        // Report units: lux, g, degrees/s and microtesla respectively.
        static constexpr uint32_t numerators[]={1000,100000000,57295780,1000};
        static constexpr uint32_t denominators[]={1,980665,1000,1};
        int32_t report[3];
        unsigned count=sensorIndex?3:1;
        for (unsigned i=0;i<count;++i)
            report[i]=nt01_sensor_scaled(values[i],numerators[sensorIndex],denominators[sensorIndex]);
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,4*count,kIODirectionNone);
        if (!buffer) return;
        if (submitReport(buffer)==kIOReturnSuccess) {
            if (!sensorGeneration) {
                static const char reportFormat[] __attribute__((section("__DATA_CONST,__const"))) =
                    "NT01_SENSOR_HID stream=%u sample=%u dsp_ticks=%llu first_report=accepted\n";
                IOLog(reportFormat,unsigned(sensorIndex),gen/2,ticks);
                if (sensorIndex>0) {
                    static const char vectorFormat[] __attribute__((section("__DATA_CONST,__const"))) =
                        "NT01_SENSOR_VECTOR stream=%u dsp_ticks=%llu xyz_milli=%d,%d,%d\n";
                    IOLog(vectorFormat,unsigned(sensorIndex),ticks,report[0],report[1],report[2]);
                }
            }
            sensorGeneration=gen;
        }
        buffer->release();
    }
    bool down=false;
    uint8_t buttons=0;   // report 2 bits held by the hardware buttons
    bool touchEnabled=false;
    // The digitizer is a separate service from the keyboard: backboardd matches digitizers by primary usage page/usage
    // (Digitizer/Touch Screen) and the Built-In flag, which a combined keyboard-first descriptor would not provide.
    bool touchOnly=false;
    bool buttonsOnly=false;
    bool eventDriverFound=false;
    IOReturn submitReport(IOMemoryDescriptor *report) {
#if defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
        return handleReport(report,kIOHIDReportTypeInput,0);
#else
        return handleReport(report,0,0);
#endif
    }
    uint32_t lastSeq=0;
    // Fingers sent as down in the previous report; a vanished identifier gets one explicit tip-up report.
    int prevIds[TOUCH_FINGERS]={-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
    int prevX[TOUCH_FINGERS]={},prevY[TOUCH_FINGERS]={};
    static unsigned transformCoordinate(int value,int maximum) {
        if(value<0)value=0;if(value>=maximum)value=maximum-1;
        return (unsigned)((long long)value*32767/(maximum-1));
    }
    // One finger set to the event driver. The touch thread (kits/sheng/TouchProbe.cpp) calls touchNotify after it publishes a frame; there is no timer
    // watching the seqlock any more (it woke the work loop every 8 ms for nothing).
    static void touchNotify(void *context) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::touchAction,self);
    }
    static IOReturn touchAction(OSObject *owner,void *,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->touchSend();
        return kIOReturnSuccess;
    }
    void touchSend() {
        NativeHidInput *self=this;
        if(!self->hasEventDriverCached())return;
        uint32_t before=native_touch_seq;
        if((before&1) || before==self->lastSeq)return;
        __asm__ volatile("dmb ish":::"memory");
        unsigned count=native_touch_count;if(count>TOUCH_FINGERS)count=TOUCH_FINGERS;
        int ids[TOUCH_FINGERS],xs[TOUCH_FINGERS],ys[TOUCH_FINGERS];
        for(unsigned i=0;i<count;++i){ids[i]=native_touch_ids[i];xs[i]=native_touch_xs[i];ys[i]=native_touch_ys[i];}
        __asm__ volatile("dmb ish":::"memory");
        if(native_touch_seq!=before)return;      // torn read: retry on the next tick
        self->lastSeq=before;
        // Sizes follow the axis maxima of TB321FU's CSOT NT36523N touch core: 16000 x 25600 (0.1 px), mapped to 0..32767.
        unsigned char report[1+TOUCH_FINGERS*6+1]={3};
        unsigned slot=0;
        int nextIds[TOUCH_FINGERS],nextX[TOUCH_FINGERS],nextY[TOUCH_FINGERS];
        for(unsigned i=0;i<count && slot<TOUCH_FINGERS;++i,++slot) {
            unsigned x=transformCoordinate(xs[i],16000),y=transformCoordinate(ys[i],25600);
            unsigned char *f=report+1+slot*6;
            f[0]=3;f[1]=(unsigned char)(ids[i]&0xff);f[2]=(unsigned char)x;f[3]=(unsigned char)(x>>8);f[4]=(unsigned char)y;f[5]=(unsigned char)(y>>8);   // tip, valid
            nextIds[slot]=ids[i];nextX[slot]=(int)x;nextY[slot]=(int)y;
        }
        const unsigned downCount=slot;
        if(downCount>=2)edge::native_touch_hid_multi[0]=edge::native_touch_hid_multi[0]+1;
        if(downCount>edge::native_touch_hid_multi[1])edge::native_touch_hid_multi[1]=downCount;
        // Identifiers that were down and are gone: tip up at the last known position. They are matched by identifier, not by slot:
        // the producer packs its fingers, so when one lifts the others move down a slot and a slot match would lift a finger still
        // down and leave the lifted one stuck.
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            const int id=self->prevIds[j];
            if(id<0)continue;
            bool kept=false;
            for(unsigned i=0;i<downCount && !kept;++i)kept=(ids[i]&0xff)==(id&0xff);
            if(kept || slot>=TOUCH_FINGERS)continue;
            unsigned char *f=report+1+slot*6;
            f[0]=2;f[1]=(unsigned char)(id&0xff);   // tip up, valid
            f[2]=(unsigned char)self->prevX[j];f[3]=(unsigned char)(self->prevX[j]>>8);
            f[4]=(unsigned char)self->prevY[j];f[5]=(unsigned char)(self->prevY[j]>>8);
            ++slot;edge::native_touch_hid_multi[2]=edge::native_touch_hid_multi[2]+1;
        }
        for(unsigned j=0;j<TOUCH_FINGERS;++j) {
            self->prevIds[j]=j<downCount?nextIds[j]:-1;
            if(j<downCount){self->prevX[j]=nextX[j];self->prevY[j]=nextY[j];}
        }
        if(!slot)return;
        report[1+TOUCH_FINGERS*6]=(unsigned char)slot;
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(6,result);
        native_touch_hid_reports=native_touch_hid_reports+1;
    }
    // The button driver's thread calls buttonsNotify on every change of the pressed set.
    static void buttonsNotify(void *context,uint32_t mask) {
        NativeHidInput *self=static_cast<NativeHidInput *>(context);
        if(self && self->inputLoop)self->inputLoop->runAction(&NativeHidInput::buttonsAction,self,reinterpret_cast<void *>(uintptr_t(mask)));
    }
    static IOReturn buttonsAction(OSObject *owner,void *mask,void *,void *,void *) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return kIOReturnSuccess;
        self->buttons=static_cast<uint8_t>(uintptr_t(mask)&0x1e);
        if(!self->hasEventDriverCached())return kIOReturnSuccess;
        unsigned char report[]={2,static_cast<unsigned char>((self->down?1:0)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(4,result);
        return kIOReturnSuccess;
    }
    bool hasEventDriverCached() {
        if(!eventDriverFound) {
            IORegistryEntry *driver=eventDriver(this,4);
            eventDriverFound=driver!=nullptr;
            if(driver && (touchEnabled || touchOnly))edge::install(driver);
        }
        return eventDriverFound;
    }
    static bool hasEventDriver(IORegistryEntry *parent,unsigned depth) {return eventDriver(parent,depth)!=nullptr;}
    // The IOHIDEventDriver below this device, if one has attached.
    static IORegistryEntry *eventDriver(IORegistryEntry *parent,unsigned depth,const char *type="IOHIDEventDriver") {
        if(!depth)return nullptr;
        OSIterator *it=parent->getChildIterator(gIOServicePlane);if(!it)return nullptr;
        IORegistryEntry *found=nullptr;
        while(OSObject *child=it->getNextObject()) {
            IORegistryEntry *entry=OSDynamicCast(IORegistryEntry,child);
            if(!entry)continue;
            found=entry->metaCast(type)?entry:eventDriver(entry,depth-1,type);
            if(found)break;
        }
        it->release();return found;
    }
    static void tick(OSObject *owner,IOTimerEventSource *source) {
        NativeHidInput *self=OSDynamicCast(NativeHidInput,owner);if(!self)return;
        if (self->sensorIndex>=0) {
#ifdef NT01_STK_ALS
            if (self->sensorIndex==coverIndex) {
                self->sendCoverReport();source->setTimeoutMS(100);return;
            }
#endif
            self->sendSensorReport();
#ifdef NT01_STK_ALS
            if (self->sensorIndex==0) {
                source->setTimeoutMS(self->alsState()>>1);
                return;
            }
#endif
            source->setTimeoutMS(self->sensorIndex?25:100);
            return;
        }
        if(self->buttonsOnly){source->setTimeoutMS(1000);return;}
        discoverSensors(self->getProvider());
        native_hid_live_checkpoint(self);
        if(self->touchOnly){source->setTimeoutMS(1000);return;}
        if(!self->down && !hasEventDriver(self,4)) {
            native_hid_input_observed(3,0);
            source->setTimeoutMS(1000);
            return;
        }
        native_hid_input_observed(3,1);
        if(!self->down && !native_hid_input_requested()) {source->setTimeoutMS(1000);return;}
        unsigned char report[]={2,static_cast<unsigned char>((self->down?0:1)|self->buttons)};
        IOBufferMemoryDescriptor *buffer=IOBufferMemoryDescriptor::withBytes(report,sizeof(report),kIODirectionNone);
        IOReturn result=buffer?self->submitReport(buffer):kIOReturnNoMemory;
        OSSafeReleaseNULL(buffer);
        native_hid_input_observed(self->down?5:4,result);
        // Always attempt release, even if down returned an error: input must
        // never be left pressed by an ambiguous report completion.
        if(!self->down) {self->down=true;source->setTimeoutMS(100);}
        else {self->down=false;source->setTimeoutMS(1000);}
    }
public:
    void setTouchOnly() {touchOnly=true;}
    void setButtonsOnly() {buttonsOnly=true;}
    IOWorkLoop *getWorkLoop() const override {return inputLoop;}
    OSString *newTransportString() const override {
        return OSString::withCString(sensorIndex==4?"GPIO":sensorIndex>=0?"SSC":buttonsOnly?"SPMI":touchOnly?"SPI":"Virtual");
    }
    OSString *newProductString() const override {
        return OSString::withCString(sensorIndex>=0?sensorName(sensorIndex):buttonsOnly?"NT01 hardware buttons":touchOnly?"Offline touch digitizer":"Offline HID input probe");
    }
#ifdef NT01_STK_ALS
    OSNumber *newVersionNumber() const override {
        // Version of this board's HID report interface, read by AppleUSBALS::probe.
        return sensorIndex==0?OSNumber::withNumber(3,32):IOHIDDevice::newVersionNumber();
    }
    IOReturn setReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) override {
        if (sensorIndex!=0) return IOHIDDevice::setReport(report,type,options);
        if (type!=kIOHIDReportTypeFeature || (options&255)) return kIOReturnUnsupported;
        uint8_t bytes[3];
        if (!report || report->getLength()!=sizeof bytes || report->readBytes(0,bytes,sizeof bytes)!=sizeof bytes)
            return kIOReturnBadArgument;
        int mode=nt01AlsReportingMode(bytes[0]);
        unsigned requested=bytes[1]|(unsigned(bytes[2])<<8);
        // IOHIDElementPrivate emits logicalMax + 1 for an untouched interval
        // when it serializes a reporting-mode-only element transaction.
        if (mode<0 || requested>nt01AlsMaxIntervalMs+1) return kIOReturnBadArgument;
        unsigned old=alsState(), interval, config;
        do {
            interval=requested==nt01AlsMaxIntervalMs+1 ? old>>1 : nt01AlsEffectiveInterval(requested);
            config=(interval<<1)|unsigned(mode);
        } while (!__atomic_compare_exchange_n(&alsConfig,&old,config,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE));
        static const char fmt[] __attribute__((section("__DATA_CONST,__const"))) =
            "NT01_ALS_CONFIG requested_ms=%u effective_ms=%u events=%u proc=%s\n";

        bool first=!__atomic_exchange_n(&loggedAlsConfig,true,__ATOMIC_RELAXED);
        if (first || old!=config) {
            char process[32]={};proc_selfname(process,sizeof process);
            IOLog(fmt,requested,interval,unsigned(mode),process);
        }

        return kIOReturnSuccess;
    }
    IOReturn getReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) override {
        if (sensorIndex==coverIndex && type==kIOHIDReportTypeInput && !(options&255)) {
            int closed=nt01_cover_closed();
            if (closed<0) return kIOReturnNotReady;
            uint8_t value=closed;
            return report && report->writeBytes(0,&value,1)==1?kIOReturnSuccess:kIOReturnBadArgument;
        }
        if (sensorIndex!=0) return IOHIDDevice::getReport(report,type,options);
        if (options&255) return kIOReturnUnsupported;
        if (type==kIOHIDReportTypeFeature) {
            if (!report || report->getLength()<3) return kIOReturnBadArgument;
            bool ready=nt01_als_ready && nt01_als_ready();
            unsigned state=alsState(), interval=state>>1;
            uint8_t feature=nt01AlsFeature(ready,state&1);
            uint8_t bytes[]={feature,uint8_t(interval),uint8_t(interval>>8)};
            if (report->writeBytes(0,bytes,sizeof bytes)!=sizeof bytes) return kIOReturnIOError;
            logAlsRead(2,feature,0);
            return kIOReturnSuccess;
        }
        if (type!=kIOHIDReportTypeInput) return kIOReturnUnsupported;
        if (!report || report->getLength()<sizeof(int32_t)) return kIOReturnBadArgument;
        uint32_t values[3];uint64_t ticks;unsigned generation=0;
        if (!nt01_sensor_snapshot || !nt01_sensor_snapshot(0,&generation,values,&ticks))
            return kIOReturnNotReady;
        const int32_t raw=nt01_sensor_scaled(values[0],1000,1);
        if (report->writeBytes(0,&raw,sizeof raw)!=sizeof raw) return kIOReturnIOError;
        logAlsRead(1,raw,ticks);
        return kIOReturnSuccess;
    }
#endif
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if(!out)return kIOReturnBadArgument;
        if(sensorIndex>=0)return sensorDescriptor(out);
        unsigned char combined[sizeof(descriptor)+sizeof(touchDescriptor)];
        size_t size;
        if(touchOnly){size=sizeof(touchDescriptor);memcpy(combined,touchDescriptor,size);}
        else if(buttonsOnly && !buttonsKeyboardCollection()){size=sizeof(consumerDescriptor);memcpy(combined,consumerDescriptor,size);}
        else{
            size=sizeof(descriptor);memcpy(combined,descriptor,size);
            // Default: one device, keyboard collection first, digitizer second (the arrangement whose event driver
            // and user client attach on hardware); the separate digitizer device is the opt-in touch-split.
            if(!buttonsOnly && touchEnabled){memcpy(combined+size,touchDescriptor,sizeof(touchDescriptor));size+=sizeof(touchDescriptor);}
        }
        *out=IOBufferMemoryDescriptor::withBytes(combined,size,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    // The built-in display's container UUID, made as NativeLegacyDisplay::containerID makes it: FNV-1a of /chosen/unique-chip-id, then of
    // the label, twice; name-based version bits, RFC 4122 variant.
    static void formatContainerUuid(char text[37]) {
        uint64_t seed=0;
        if(IORegistryEntry *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane)) {
            OSData *id=OSDynamicCast(OSData,chosen->getProperty("unique-chip-id"));
            if(id && id->getLength()>=sizeof(seed))memcpy(&seed,id->getBytesNoCopy(),sizeof(seed));
            chosen->release();
        }
        static const char label[]="builtin-display-container";
        uint8_t u[16];uint64_t h=0xcbf29ce484222325ull;
        for(unsigned i=0;i<8;++i)h=(h^((seed>>(8*i))&0xff))*0x100000001b3ull;
        for(unsigned half=0;half<2;++half) {
            for(const char *c=label;*c;++c)h=(h^(uint8_t)*c)*0x100000001b3ull;
            h=(h^half)*0x100000001b3ull;
            for(unsigned i=0;i<8;++i)u[half*8+i]=(uint8_t)(h>>(8*i));
        }
        u[6]=(uint8_t)((u[6]&0x0f)|0x50);u[8]=(uint8_t)((u[8]&0x3f)|0x80);
        static const char uuidFormat[] __attribute__((section("__DATA_CONST,__const"))) =
            "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X";
        snprintf(text,37,uuidFormat,u[0],u[1],u[2],u[3],u[4],u[5],u[6],u[7],
                 u[8],u[9],u[10],u[11],u[12],u[13],u[14],u[15]);
    }
    void publishContainerID() {
        char text[37];
        formatContainerUuid(text);
        setProperty("kUSBContainerID",text);
        // WindowServer's digitizer listener (WSHIDDisplayEventListener::handle_digitizer_added) reads the service's "displayUUID" string
        // and looks the display up by it; the framebuffer publishes the same UUID as IOMFBUUID (NativeLegacyDisplay). Without the
        // property: "digitizer service has no usable displayUUID property; treating as no digitizer added" (macOS run41).
        setProperty("displayUUID",text);
    }
#endif
    bool start(IOService *provider) override {
        inputLoop=IOWorkLoop::workLoop();if(!inputLoop)return false;
        // Request the normal generic HID event personality for this owned
        // keyboard. This is a matching property, not a client entitlement.
        if(!setProperty("HIDDefaultBehavior",true))return false;
        if (sensorIndex>=0) {
            setProperty("Built-In",true);
            if (!IOHIDDevice::start(provider)) return false;
            timer=IOTimerEventSource::timerEventSource(this,tick);
            if (!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
                OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
            }
            timer->setTimeoutMS(25);
            return true;
        }
        unsigned touch=0, touchStage=0;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        unsigned autoSwipe=0;
#else
        unsigned autoSwipe=1;
#endif
        PE_parse_boot_argn("nt01-auto-swipe",&autoSwipe,sizeof(autoSwipe));
        PE_parse_boot_argn("touch",&touchStage,sizeof(touchStage));
        touchEnabled=!buttonsOnly && ((PE_parse_boot_argn("touch-hid",&touch,sizeof(touch)) && touch==1) || (autoSwipe!=0) || (touchStage>=4));
        // DigitizerCollectionDispatch: IOHIDEventDriver (setDigitizerProperties) reads it up the service plane and then sends each
        // report's fingers as one digitizer collection with a child per finger. Without it a touch screen gets one event per finger,
        // and backboardd takes each as the whole touch set, so no two fingers are ever down together for UIKit (no pinch, no
        // multi-finger or system gestures).
        if(!buttonsOnly && (touchOnly||touchEnabled)){setProperty("Built-In",true);setProperty("DisplayIntegrated",true);setProperty("DigitizerCollectionDispatch",true);}
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        // Always mark built-in so OSK / HID policies never mistake the tablet's button probe for an external keyboard.
        setProperty("Built-In",true);
        // macOS: WindowServer ties a digitizer to the display whose container ID equals the digitizer's kUSBContainerID (a UUID string,
        // read up the service plane as from a USB device); the built-in display publishes that ID in its EDID (NativeLegacyDisplay.cpp).
        if(!buttonsOnly && (touchOnly||touchEnabled))publishContainerID();
#endif
        if(!IOHIDDevice::start(provider))return false;
        timer=IOTimerEventSource::timerEventSource(this,tick);
        if(!timer || inputLoop->addEventSource(timer)!=kIOReturnSuccess) {
            OSSafeReleaseNULL(timer);IOHIDDevice::stop(provider);return false;
        }
        if(!buttonsOnly && (touchOnly||touchEnabled)) {
            if(&native_touch_set_sink)native_touch_set_sink(&NativeHidInput::touchNotify,this);
        }
        if(!touchOnly && &native_buttons_set_sink)native_buttons_set_sink(&NativeHidInput::buttonsNotify,this);
        setProperty("OfflineInputProbe",true);
        if(!buttonsOnly)native_hid_input_observed(2,0);
        timer->setTimeoutMS(1000);return true;
    }
    void stop(IOService *provider) override {
        if(sensorIndex<0 && !buttonsOnly && (touchOnly||touchEnabled) && &native_touch_set_sink)native_touch_set_sink(nullptr,nullptr);
        if(sensorIndex<0 && !touchOnly && &native_buttons_set_sink)native_buttons_set_sink(nullptr,nullptr);
        if(timer){timer->cancelTimeout();inputLoop->removeEventSource(timer);OSSafeReleaseNULL(timer);}
        IOHIDDevice::stop(provider);
    }
    void free() override {OSSafeReleaseNULL(inputLoop);IOHIDDevice::free();}
};
OSDefineMetaClassAndStructors(NativeHidInput,IOHIDDevice)
extern "C" IOService *native_hid_input_allocate(void) {return new NativeHidInput;}
extern "C" IOService *native_hid_touch_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setTouchOnly();return device;}
extern "C" IOService *native_hid_buttons_allocate(void) {NativeHidInput *device=new NativeHidInput;if(device)device->setButtonsOnly();return device;}

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX && defined(NATIVE_HID_SOURCE_API) && NATIVE_HID_SOURCE_API
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <IOKit/IOLocks.h>
#include "Tb321fuTouchScreenHid.h"
#include "Tb321fuTouchNative.h"
#include "Tb321fuTouchGesture.h"

extern "C" {
volatile uint32_t tb321fu_screen_ready = 0;
volatile uint32_t tb321fu_screen_uuid_on_svc = 0;
volatile uint32_t tb321fu_screen_reports = 0;
volatile uint32_t tb321fu_screen_downs = 0;
volatile uint32_t tb321fu_screen_ups = 0;
volatile uint32_t tb321fu_screen_cancels = 0;
volatile uint32_t tb321fu_screen_max_fingers = 0;
volatile uint32_t tb321fu_screen_errors = 0;
volatile uint32_t tb321fu_touch_mode = 0;   // 0=Direct Touch, 1=Trackpad
volatile uint32_t tb321fu_touch_rot = 0;    // 0/90/180/270 deg
volatile uint32_t tb321fu_trackpad_ready = 0;
volatile uint32_t tb321fu_trackpad_reports = 0;
}

// Native macOS 27.3 Direct Multi-Touch IOHIDDevice (Digitizer 0x0D / Touch Screen 0x04).
// Uses non-Apple VID/PID (0x1af4/0x5453), physical panel dimensions in 0.1 mm (118.5 x 189.6 mm),
// Untouch (0x34) cancellation, 1-based Contact IDs, and race-free displayUUID == IOMFBUUID copy
// onto child IOHIDEventService inside gIOFirstPublishNotification before WindowServer/BackBoard reads it.
class Tb321fuTouchScreenHID : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb321fuTouchScreenHID)
    IOWorkLoop *loop = nullptr;
    IONotifier *eventNotif = nullptr;
    char uuidStr[37] = {};

    static bool queryDisplayUuid(char out[37]) {
        bool found = false;
        OSDictionary *match = IOService::serviceMatching("NativeLegacyDisplay");
        if (!match) return false;
        if (OSIterator *it = IOService::getMatchingServices(match)) {
            while (OSObject *o = it->getNextObject()) {
                IOService *svc = OSDynamicCast(IOService, o);
                if (!svc) continue;
                const OSString *u = OSDynamicCast(OSString, svc->getProperty("IOMFBUUID"));
                if (u && tb321futouch::screenUuidValid(u->getCStringNoCopy())) {
                    strlcpy(out, u->getCStringNoCopy(), 37);
                    found = true;
                    break;
                }
            }
            it->release();
        }
        match->release();
        return found;
    }

    static bool eventServicePublished(void *target, void *, IOService *service, IONotifier *) {
        auto *self = static_cast<Tb321fuTouchScreenHID *>(target);
        if (!self || !service) return true;
        for (IOService *p = service->getProvider(); p; p = p->getProvider()) {
            if (p == self) {
                service->setProperty("Built-In", kOSBooleanTrue);
                service->setProperty("DisplayIntegrated", kOSBooleanTrue);
                service->setProperty("PrimaryUsagePage", (unsigned long long)tb321futouch::kPageDigitizer, 32);
                service->setProperty("PrimaryUsage", (unsigned long long)tb321futouch::kUsageTouchScreen, 32);
                if (OSString *uuid = OSDynamicCast(OSString, self->getProperty("displayUUID"))) {
                    service->setProperty("displayUUID", uuid);
                    service->setProperty("kUSBContainerID", uuid);
                    if (OSDynamicCast(OSString, service->getProperty("displayUUID"))) {
                        __atomic_store_n(&tb321fu_screen_uuid_on_svc, 1u, __ATOMIC_RELEASE);
                    }
                    IOLog("[TB321FU-TOUCH] native direct-touch event service %s paired displayUUID=%s\n",
                          service->getMetaClass()->getClassName(), uuid->getCStringNoCopy());
                }
                break;
            }
        }
        return true;
    }

public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("NT36523N Touch Screen"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(tb321futouch::kScreenVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(tb321futouch::kScreenProductId, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(tb321futouch::kScreenLocationId, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(tb321futouch::kPageDigitizer, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(tb321futouch::kUsageTouchScreen, 32); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(
            tb321futouch::kScreenDescriptor.bytes,
            tb321futouch::kScreenDescriptor.length,
            kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        if (!loop) return false;
        if (!queryDisplayUuid(uuidStr)) {
            NativeHidInput::formatContainerUuid(uuidStr);
        }
        setProperty("Built-In", kOSBooleanTrue);
        setProperty("DisplayIntegrated", kOSBooleanTrue);
        setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        setProperty("HIDDefaultBehavior", kOSBooleanTrue);
        setProperty("PrimaryUsagePage", (unsigned long long)tb321futouch::kPageDigitizer, 32);
        setProperty("PrimaryUsage", (unsigned long long)tb321futouch::kUsageTouchScreen, 32);
        setProperty("kUSBContainerID", uuidStr);
        setProperty("displayUUID", uuidStr);

        // Arm first-publish notification BEFORE IOHIDDevice::start() so displayUUID is attached to
        // child IOHIDEventService atomically before WindowServer/BackBoard reads it.
        if (OSDictionary *match = IOService::serviceMatching("IOHIDEventService")) {
            eventNotif = IOService::addMatchingNotification(
                gIOFirstPublishNotification, match, &eventServicePublished, this, nullptr, 0);
            match->release();
        }
        if (!IOHIDDevice::start(provider)) {
            if (eventNotif) { eventNotif->remove(); eventNotif = nullptr; }
            return false;
        }
        IOLog("[TB321FU-TOUCH] Tb321fuTouchScreenHID started (displayUUID=%s, phys=%dx%d 0.1mm)\n",
              uuidStr, tb321futouch::kScreenPhysW, tb321futouch::kScreenPhysH);
        return true;
    }

    void stop(IOService *provider) override {
        if (eventNotif) { eventNotif->remove(); eventNotif = nullptr; }
        IOHIDDevice::stop(provider);
    }

    void free() override {
        if (eventNotif) { eventNotif->remove(); eventNotif = nullptr; }
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }

    IOReturn sendNativeReport(const uint8_t report[tb321futouch::kScreenReportBytes]) {
        auto *desc = IOBufferMemoryDescriptor::withBytes(report, tb321futouch::kScreenReportBytes, kIODirectionNone);
        if (!desc) return kIOReturnNoMemory;
        const IOReturn rc = handleReport(desc, kIOHIDReportTypeInput, 0);
        desc->release();
        return rc;
    }
};
OSDefineMetaClassAndStructors(Tb321fuTouchScreenHID, IOHIDDevice)

static Tb321fuTouchScreenHID *gTbScreen = nullptr;
static IOLock *gTbScreenLock = nullptr;
static tb321futouch::NativeRouter gTbScreenRouter;
static tb321futouch::TbGestureEngine gTbGesture;
static tb321futouch::TbTouchActionRing gTbActionRing;
static tb321futouch::TbGestureOutput gTbGestureOut;

// Dedicated Relative Trackpad IOHIDDevice (non-Apple VID/PID 0x1af4/0x5454) used in Trackpad Mode
// (4-finger quick tap or kern.tb321fu.touch_mode=1) for smooth relative cursor, tap-click, tap-drag,
// 2-finger smooth scroll + inertial coasting (0.998^ms), and right-click.
class Tb321fuTouchTrackpadHID : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb321fuTouchTrackpadHID)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *inertiaTimer = nullptr;

    static void inertiaTick(OSObject *owner, IOTimerEventSource *src) {
        auto *self = OSDynamicCast(Tb321fuTouchTrackpadHID, owner);
        if (!self || !gTbScreenLock) return;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        const uint64_t nowMs = ns / 1000000ULL;

        bool send = false, keepGoing = false;
        int8_t wh = 0, pan = 0;
        IOLockLock(gTbScreenLock);
        if (gTbGesture.inertiaActive) {
            send = gTbGesture.tickInertia(nowMs, gTbGestureOut);
            wh = gTbGestureOut.wheel;
            pan = gTbGestureOut.pan;
            keepGoing = gTbGesture.inertiaActive;
        }
        IOLockUnlock(gTbScreenLock);

        if (send) {
            (void)self->sendRel(0u, 0, 0, wh, pan);
        }
        if (keepGoing && src) {
            src->setTimeoutMS(8);
        }
    }

    static IOReturn armInertiaAction(OSObject *owner, void *enableArg, void *, void *, void *) {
        auto *self = OSDynamicCast(Tb321fuTouchTrackpadHID, owner);
        if (!self || !self->inertiaTimer) return kIOReturnSuccess;
        if (enableArg != nullptr) {
            self->inertiaTimer->setTimeoutMS(8);
        } else {
            self->inertiaTimer->cancelTimeout();
        }
        return kIOReturnSuccess;
    }

public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Lenovo"); }
    OSString *newProductString() const override { return OSString::withCString("TB321FU Touch Trackpad"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(tb321futouch::kScreenVendorId, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x5454u, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x54425450u, 32); }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x01, // Generic Desktop / Mouse, Report ID 1
            0x09,0x01, 0xa1,0x00,                       // Pointer
            0x05,0x09, 0x19,0x01, 0x29,0x03,            // Buttons 1..3
            0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x03, 0x81,0x02,
            0x75,0x05, 0x95,0x01, 0x81,0x03,            // 5-bit padding
            0x05,0x01, 0x09,0x30, 0x09,0x31,            // Relative X, Y (int16)
            0x16,0x01,0x80, 0x26,0xff,0x7f, 0x75,0x10, 0x95,0x02, 0x81,0x06,
            0x09,0x38, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x01, 0x81,0x06, // Relative Wheel
            0x05,0x0c, 0x0a,0x38,0x02, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x01, 0x81,0x06, // Relative AC Pan
            0xc0, 0xc0
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        if (!loop) return false;
        setProperty("Built-In", kOSBooleanTrue);
        setProperty("HIDDefaultBehavior", kOSBooleanTrue);
        setProperty("PrimaryUsagePage", (unsigned long long)0x01, 32);
        setProperty("PrimaryUsage", (unsigned long long)0x02, 32);
        if (!IOHIDDevice::start(provider)) return false;
        inertiaTimer = IOTimerEventSource::timerEventSource(this, &Tb321fuTouchTrackpadHID::inertiaTick);
        if (inertiaTimer && loop->addEventSource(inertiaTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(inertiaTimer);
        }
        return true;
    }

    void stop(IOService *provider) override {
        if (inertiaTimer) {
            inertiaTimer->cancelTimeout();
            if (loop) loop->removeEventSource(inertiaTimer);
            OSSafeReleaseNULL(inertiaTimer);
        }
        IOHIDDevice::stop(provider);
    }

    void free() override {
        OSSafeReleaseNULL(inertiaTimer);
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }

    void setInertiaArmed(bool on) {
        if (loop && inertiaTimer) {
            loop->runAction(&Tb321fuTouchTrackpadHID::armInertiaAction, this,
                            on ? reinterpret_cast<void *>(1) : nullptr);
        }
    }

    IOReturn sendRel(uint8_t buttons, int16_t dx, int16_t dy, int8_t wheel, int8_t pan) {
        const uint16_t ux = static_cast<uint16_t>(dx);
        const uint16_t uy = static_cast<uint16_t>(dy);
        const uint8_t report[8] = {
            1u, buttons,
            static_cast<uint8_t>(ux & 0xffu), static_cast<uint8_t>(ux >> 8),
            static_cast<uint8_t>(uy & 0xffu), static_cast<uint8_t>(uy >> 8),
            static_cast<uint8_t>(wheel), static_cast<uint8_t>(pan)
        };
        auto *desc = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        if (!desc) return kIOReturnNoMemory;
        const IOReturn rc = handleReport(desc, kIOHIDReportTypeInput, 0);
        desc->release();
        if (rc == kIOReturnSuccess) {
            __atomic_fetch_add(&tb321fu_trackpad_reports, 1u, __ATOMIC_RELAXED);
        }
        return rc;
    }
};
OSDefineMetaClassAndStructors(Tb321fuTouchTrackpadHID, IOHIDDevice)

static Tb321fuTouchTrackpadHID *gTbTrackpad = nullptr;
static bool gTbInertiaArmed = false;

// Dedicated Mouse-only absolute pointer IOHIDDevice for macOS 27.3 Aqua desktop UX (fallback via touch-native=0):
//   - 1-finger tap / drag: cursor warp + Left Click / Drag (Button 1)
//   - 1-finger stationary long-press (>=550 ms): Right Click (Button 2)
//   - 2-finger drag: smooth Vertical Wheel + Horizontal AC Pan scroll
//   - 2-finger quick tap (<300 ms): Right Click (Button 2)
class Tb321fuTouchPointer : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb321fuTouchPointer)
    IOWorkLoop *loop = nullptr;
public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("TB321FU Touch Pointer"); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x01, // Generic Desktop / Mouse, Report ID 1
            0x09,0x01, 0xa1,0x00,                       // Pointer
            0x05,0x09, 0x19,0x01, 0x29,0x02,            // Usage Min Button 1, Max Button 2 (Left + Right)
            0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x02, 0x81,0x02,
            0x75,0x06, 0x95,0x01, 0x81,0x03,            // 6-bit padding
            0x05,0x01, 0x09,0x30, 0x09,0x31,            // Absolute X, Y (0..32767)
            0x15,0x00, 0x26,0xff,0x7f, 0x75,0x10, 0x95,0x02, 0x81,0x02,
            0x09,0x38, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x01, 0x81,0x06, // Relative Wheel
            0x05,0x0c, 0x0a,0x38,0x02, 0x15,0x81, 0x25,0x7f, 0x75,0x08, 0x95,0x01, 0x81,0x06, // Relative AC Pan
            0xc0, 0xc0
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        if (!loop) return false;
        setProperty("Built-In", true);
        setProperty("HIDDefaultBehavior", true);
        setProperty("PrimaryUsagePage", (unsigned long long)0x01, 32);
        setProperty("PrimaryUsage", (unsigned long long)0x02, 32);
        return IOHIDDevice::start(provider);
    }
    void free() override {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
    IOReturn send(uint8_t buttons, uint16_t x, uint16_t y, int8_t wheel, int8_t pan) {
        const uint8_t report[8] = {
            1u, buttons,
            static_cast<uint8_t>(x & 0xffu), static_cast<uint8_t>(x >> 8),
            static_cast<uint8_t>(y & 0xffu), static_cast<uint8_t>(y >> 8),
            static_cast<uint8_t>(wheel), static_cast<uint8_t>(pan)
        };
        auto *desc = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
        if (!desc) return kIOReturnNoMemory;
        const IOReturn rc = handleReport(desc, kIOHIDReportTypeInput, 0);
        desc->release();
        return rc;
    }
};
OSDefineMetaClassAndStructors(Tb321fuTouchPointer, IOHIDDevice)

class Tb321fuSystemWake : public IOHIDDevice {
    OSDeclareDefaultStructors(Tb321fuSystemWake)
    IOWorkLoop *loop = nullptr;
public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("TB321FU System Wake"); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        static const uint8_t bytes[] = {
            0x05,0x01, 0x09,0x80, 0xa1,0x01, 0x85,0x01, // System Control, Report 1
            0x09,0x83, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01, 0x81,0x02,
            0x75,0x07, 0x81,0x03, 0xc0                  // System Wake Up
        };
        *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        loop = IOWorkLoop::workLoop();
        return loop && setProperty("Built-In", true) && setProperty("HIDDefaultBehavior", true)
            && IOHIDDevice::start(provider);
    }
    void free() override {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }
    void pulseWake() {
        const uint8_t dn[2] = {1u, 1u}, up[2] = {1u, 0u};
        if (auto *d = IOBufferMemoryDescriptor::withBytes(dn, 2, kIODirectionNone)) {
            (void)handleReport(d, kIOHIDReportTypeInput, 0); d->release();
        }
        IOSleep(2);
        if (auto *u = IOBufferMemoryDescriptor::withBytes(up, 2, kIODirectionNone)) {
            (void)handleReport(u, kIOHIDReportTypeInput, 0); u->release();
        }
    }
};
OSDefineMetaClassAndStructors(Tb321fuSystemWake, IOHIDDevice)

extern "C" {
volatile uint32_t tb321fu_ptr_ready = 0;
volatile uint32_t tb321fu_ptr_downs = 0, tb321fu_ptr_ups = 0;
volatile uint32_t tb321fu_ptr_scrolls = 0, tb321fu_ptr_rclicks = 0, tb321fu_ptr_errors = 0;
}

static Tb321fuTouchPointer *gTbPointer = nullptr;
static Tb321fuSystemWake *gTbWake = nullptr;

static void tb321fu_ensure_system_wake(IOService *provider) {
    if (!provider || __atomic_load_n(&gTbWake, __ATOMIC_ACQUIRE)) return;
    auto *w = new Tb321fuSystemWake;
    if (w) {
        bool att = w->init() && w->attach(provider);
        if (att && w->start(provider)) {
            __atomic_store_n(&gTbWake, w, __ATOMIC_RELEASE);
        } else {
            if (att) w->detach(provider);
            w->release();
        }
    }
}

extern "C" IOService *tb321fu_touch_screen_start(IOService *provider) {
    if (!provider) return nullptr;
    tb321fu_ensure_system_wake(provider);
    if (!gTbScreenLock) gTbScreenLock = IOLockAlloc();
    if (!gTbScreenLock) return nullptr;

    // Also start dedicated relative Trackpad HID service alongside Direct Touch Screen.
    if (!__atomic_load_n(&gTbTrackpad, __ATOMIC_ACQUIRE)) {
        auto *tp = new Tb321fuTouchTrackpadHID;
        if (tp) {
            bool tpAtt = tp->init() && tp->attach(provider);
            if (tpAtt && tp->start(provider)) {
                __atomic_store_n(&gTbTrackpad, tp, __ATOMIC_RELEASE);
                __atomic_store_n(&tb321fu_trackpad_ready, 1u, __ATOMIC_RELEASE);
            } else {
                if (tpAtt) tp->detach(provider);
                tp->release();
            }
        }
    }

    auto *dev = new Tb321fuTouchScreenHID;
    if (!dev) return nullptr;
    bool att = dev->init() && dev->attach(provider);
    if (att && dev->start(provider)) {
        IOLockLock(gTbScreenLock);
        tb321futouch::nativeReset(gTbScreenRouter);
        gTbGesture.reset(__atomic_load_n(&tb321fu_touch_mode, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&tb321fu_touch_rot, __ATOMIC_ACQUIRE));
        gTbActionRing.reset();
        IOLockUnlock(gTbScreenLock);
        __atomic_store_n(&gTbScreen, dev, __ATOMIC_RELEASE);
        __atomic_store_n(&tb321fu_screen_ready, 1u, __ATOMIC_RELEASE);
        return dev;
    }
    if (att) dev->detach(provider);
    dev->release();
    return nullptr;
}

extern "C" void tb321fu_touch_screen_cancel(void);

extern "C" void tb321fu_touch_set_mode(uint32_t mode) {
    const uint32_t m = (mode != 0u) ? tb321futouch::TB_TOUCH_MODE_TRACKPAD : tb321futouch::TB_TOUCH_MODE_DIRECT;
    bool needBtnRelease = false;
    bool disarmInertia = false;
    tb321futouch::NativeOut cancelOut = {};
    uint32_t cancels = 0;
    if (gTbScreenLock) {
        IOLockLock(gTbScreenLock);
        __atomic_store_n(&tb321fu_touch_mode, m, __ATOMIC_RELEASE);
        if (m == tb321futouch::TB_TOUCH_MODE_TRACKPAD && gTbGesture.screenActive) {
            tb321futouch::nativeCancel(gTbScreenRouter, cancelOut);
            cancels = gTbScreenRouter.cancels;
            gTbGesture.screenActive = false;
        }
        needBtnRelease = gTbGesture.setMode(m);
        if (m != tb321futouch::TB_TOUCH_MODE_TRACKPAD && gTbInertiaArmed) {
            gTbInertiaArmed = false;
            disarmInertia = true;
        }
        IOLockUnlock(gTbScreenLock);
    } else {
        __atomic_store_n(&tb321fu_touch_mode, m, __ATOMIC_RELEASE);
    }
    if (auto *tp = __atomic_load_n(&gTbTrackpad, __ATOMIC_ACQUIRE)) {
        if (needBtnRelease) (void)tp->sendRel(0u, 0, 0, 0, 0);
        if (disarmInertia) tp->setInertiaArmed(false);
    }
    if (cancelOut.count > 0) {
        if (auto *dev = __atomic_load_n(&gTbScreen, __ATOMIC_ACQUIRE)) {
            for (unsigned r = 0; r < cancelOut.count; ++r) {
                if (dev->sendNativeReport(cancelOut.report[r]) == kIOReturnSuccess) {
                    __atomic_fetch_add(&tb321fu_screen_reports, 1u, __ATOMIC_RELAXED);
                } else {
                    __atomic_fetch_add(&tb321fu_screen_errors, 1u, __ATOMIC_RELAXED);
                }
            }
            __atomic_store_n(&tb321fu_screen_cancels, cancels, __ATOMIC_RELAXED);
        }
    }
}

extern "C" void tb321fu_touch_set_rot(uint32_t deg) {
    if (deg != 0u && deg != 90u && deg != 180u && deg != 270u) return;
    __atomic_store_n(&tb321fu_touch_rot, deg, __ATOMIC_RELEASE);
    if (gTbScreenLock) {
        IOLockLock(gTbScreenLock);
        gTbGesture.setRotation(deg);
        IOLockUnlock(gTbScreenLock);
    }
}

extern "C" bool tb321fu_touch_pop_action(uint32_t *seq, uint8_t *action, int16_t *arg) {
    if (!gTbScreenLock) return false;
    tb321futouch::TbTouchActionEvent ev = {};
    IOLockLock(gTbScreenLock);
    const bool ok = gTbActionRing.pop(ev);
    IOLockUnlock(gTbScreenLock);
    if (!ok) return false;
    if (seq) *seq = ev.seq;
    if (action) *action = ev.action;
    if (arg) *arg = ev.arg;
    return true;
}

extern "C" unsigned tb321fu_touch_gesture_report(char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    tb321futouch::TbGestureStats st = {};
    uint32_t pending = 0;
    uint32_t mode = __atomic_load_n(&tb321fu_touch_mode, __ATOMIC_ACQUIRE);
    uint32_t rot = __atomic_load_n(&tb321fu_touch_rot, __ATOMIC_ACQUIRE);
    if (gTbScreenLock) {
        IOLockLock(gTbScreenLock);
        st = gTbGesture.stats;
        pending = gTbActionRing.pending();
        IOLockUnlock(gTbScreenLock);
    }
    const int n = snprintf(out, cap,
        "TB321FU touch-gesture: mode=%u(%s) rot=%u tp_ready=%u tp_rep=%u "
        "frames=%u sw=%u osk=%u g3=%u g4=%u pinch=%u tap=%u rclk=%u drag=%u scr=%u iner=%u bezel=%u q=%u\n",
        mode, mode ? "trackpad" : "direct", rot,
        __atomic_load_n(&tb321fu_trackpad_ready, __ATOMIC_RELAXED),
        __atomic_load_n(&tb321fu_trackpad_reports, __ATOMIC_RELAXED),
        st.frames, st.modeSwitches, st.oskToggles, st.gestures3f, st.gestures4f,
        st.pinches, st.tapClicks, st.rightClicks, st.tapDrags, st.scrollTicks,
        st.inertiaTicks, st.bezelRejected, pending);
    if (n <= 0) return 0;
    return static_cast<size_t>(n) >= cap ? static_cast<unsigned>(cap - 1u) : static_cast<unsigned>(n);
}

extern "C" void tb321fu_touch_screen_frame(unsigned count, const int *ids, const int *xs, const int *ys,
                                           unsigned maxX, unsigned maxY) {
    auto *dev = __atomic_load_n(&gTbScreen, __ATOMIC_ACQUIRE);
    if (!dev || !gTbScreenLock || !maxX || !maxY) return;
    auto *tp = __atomic_load_n(&gTbTrackpad, __ATOMIC_ACQUIRE);

    tb321futouch::TbGestureContact gc[tb321futouch::TbGestureEngine::kMaxSlots] = {};
    const unsigned n = count > tb321futouch::TbGestureEngine::kMaxSlots
        ? tb321futouch::TbGestureEngine::kMaxSlots : count;
    for (unsigned i = 0; i < n; ++i) {
        gc[i].id = static_cast<uint8_t>(ids[i] & 0xff);
        gc[i].x = xs[i];
        gc[i].y = ys[i];
    }

    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t nowMs = ns / 1000000ULL;

    bool passToScreen = false, cancelScreen = false, sendRel = false;
    bool inertiaChanged = false, armInertia = false;
    uint8_t relBtns = 0, clickPulse = 0;
    int16_t relDx = 0, relDy = 0;
    int8_t relWh = 0, relPan = 0;
    unsigned filtCount = 0;
    tb321futouch::NativeContact nc[tb321futouch::kScreenSlots] = {};

    IOLockLock(gTbScreenLock);
    gTbGesture.setRotation(__atomic_load_n(&tb321fu_touch_rot, __ATOMIC_ACQUIRE));
    gTbGesture.update(gc, n, static_cast<int32_t>(maxX), static_cast<int32_t>(maxY), nowMs, gTbGestureOut);

    if (gTbGestureOut.action != tb321futouch::TB_ACT_NONE) {
        gTbActionRing.push(gTbGestureOut.action, gTbGestureOut.actionArg);
        if (gTbGestureOut.action == tb321futouch::TB_ACT_MODE_DIRECT ||
            gTbGestureOut.action == tb321futouch::TB_ACT_MODE_TRACKPAD) {
            __atomic_store_n(&tb321fu_touch_mode, gTbGesture.mode, __ATOMIC_RELEASE);
        }
    }

    passToScreen = gTbGestureOut.passToScreen;
    cancelScreen = gTbGestureOut.cancelScreen;
    sendRel = gTbGestureOut.sendRel;
    relBtns = gTbGestureOut.buttons;
    clickPulse = gTbGestureOut.clickPulseBtn;
    relDx = gTbGestureOut.relDx;
    relDy = gTbGestureOut.relDy;
    relWh = gTbGestureOut.wheel;
    relPan = gTbGestureOut.pan;
    armInertia = gTbGesture.inertiaActive;
    if (armInertia != gTbInertiaArmed) {
        gTbInertiaArmed = armInertia;
        inertiaChanged = true;
    }

    filtCount = gTbGestureOut.filteredCount > tb321futouch::kScreenSlots
        ? tb321futouch::kScreenSlots : gTbGestureOut.filteredCount;
    for (unsigned i = 0; i < filtCount; ++i) {
        nc[i].id = static_cast<uint8_t>(gTbGestureOut.filteredIds[i] & 0xff);
        nc[i].palm = false;
        nc[i].x = gTbGestureOut.filteredXs[i];
        nc[i].y = gTbGestureOut.filteredYs[i];
    }

    tb321futouch::NativeOut out = {};
    uint32_t downs = 0, ups = 0, cancels = 0, maxF = 0;
    if (cancelScreen) {
        tb321futouch::nativeCancel(gTbScreenRouter, out);
        cancels = gTbScreenRouter.cancels;
    } else if (passToScreen) {
        // screenScale divides by (size - 1); pass maxX + 1 and maxY + 1 so 0..maxX maps cleanly to 0..32767.
        tb321futouch::nativeUpdate(gTbScreenRouter, nc, filtCount, static_cast<int32_t>(maxX + 1u),
                                   static_cast<int32_t>(maxY + 1u), out);
        downs = gTbScreenRouter.downs;
        ups = gTbScreenRouter.ups;
        cancels = gTbScreenRouter.cancels;
        maxF = gTbScreenRouter.maxFingers;
    }
    IOLockUnlock(gTbScreenLock);

    if (tp) {
        if (sendRel) {
            if (clickPulse != 0u) {
                (void)tp->sendRel(clickPulse, 0, 0, 0, 0);
                IODelay(200);
                (void)tp->sendRel(0u, 0, 0, 0, 0);
            } else {
                (void)tp->sendRel(relBtns, relDx, relDy, relWh, relPan);
            }
        }
        if (inertiaChanged) tp->setInertiaArmed(armInertia);
    }

    for (unsigned r = 0; r < out.count; ++r) {
        if (dev->sendNativeReport(out.report[r]) == kIOReturnSuccess) {
            __atomic_fetch_add(&tb321fu_screen_reports, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&tb321fu_screen_errors, 1u, __ATOMIC_RELAXED);
        }
    }
    if (passToScreen) {
        __atomic_store_n(&tb321fu_screen_downs, downs, __ATOMIC_RELAXED);
        __atomic_store_n(&tb321fu_screen_ups, ups, __ATOMIC_RELAXED);
        __atomic_store_n(&tb321fu_screen_cancels, cancels, __ATOMIC_RELAXED);
        __atomic_store_n(&tb321fu_screen_max_fingers, maxF, __ATOMIC_RELAXED);
    } else if (cancelScreen) {
        __atomic_store_n(&tb321fu_screen_cancels, cancels, __ATOMIC_RELAXED);
    }
}

extern "C" void tb321fu_touch_screen_cancel(void) {
    auto *dev = __atomic_load_n(&gTbScreen, __ATOMIC_ACQUIRE);
    if (!dev || !gTbScreenLock) return;
    tb321futouch::NativeOut out;
    bool needBtnRelease = false;
    bool disarmInertia = false;
    IOLockLock(gTbScreenLock);
    needBtnRelease = gTbGesture.resetContacts();
    if (gTbInertiaArmed) {
        gTbInertiaArmed = false;
        disarmInertia = true;
    }
    tb321futouch::nativeCancel(gTbScreenRouter, out);
    const uint32_t cancels = gTbScreenRouter.cancels;
    IOLockUnlock(gTbScreenLock);
    if (auto *tp = __atomic_load_n(&gTbTrackpad, __ATOMIC_ACQUIRE)) {
        if (needBtnRelease) (void)tp->sendRel(0u, 0, 0, 0, 0);
        if (disarmInertia) tp->setInertiaArmed(false);
    }
    for (unsigned r = 0; r < out.count; ++r) {
        if (dev->sendNativeReport(out.report[r]) == kIOReturnSuccess) {
            __atomic_fetch_add(&tb321fu_screen_reports, 1u, __ATOMIC_RELAXED);
        } else {
            __atomic_fetch_add(&tb321fu_screen_errors, 1u, __ATOMIC_RELAXED);
        }
    }
    __atomic_store_n(&tb321fu_screen_cancels, cancels, __ATOMIC_RELAXED);
}

extern "C" IOService *tb321fu_touch_pointer_start(IOService *provider) {
    if (!provider) return nullptr;
    tb321fu_ensure_system_wake(provider);
    auto *dev = new Tb321fuTouchPointer;
    if (!dev) return nullptr;
    bool att = dev->init() && dev->attach(provider);
    if (att && dev->start(provider)) {
        __atomic_store_n(&gTbPointer, dev, __ATOMIC_RELEASE);
        __atomic_store_n(&tb321fu_ptr_ready, 1u, __ATOMIC_RELEASE);
        return dev;
    }
    if (att) dev->detach(provider);
    dev->release();
    return nullptr;
}

static inline int32_t tbPtrAbs(int32_t v) { return v < 0 ? -v : v; }
static inline int8_t tbPtrClampI8(int32_t v) {
    if (v > 15) return 15;
    if (v < -15) return -15;
    return static_cast<int8_t>(v);
}

extern "C" void tb321fu_touch_pointer_frame(unsigned count, const int *ids, const int *xs, const int *ys,
                                            unsigned maxX, unsigned maxY) {
    auto *dev = __atomic_load_n(&gTbPointer, __ATOMIC_ACQUIRE);
    if (!dev || !maxX || !maxY) return;

    static int primaryId = 0;
    static uint16_t curX = 0, curY = 0, downX = 0, downY = 0;
    static bool leftDown = false, dragUnlocked = false, waitLift = false, twoActive = false, twoScrolled = false;
    static uint64_t downAbs = 0, twoStartAbs = 0, lpThreshAbs = 0, twoTapMaxAbs = 0;
    static int32_t twoStartX = 0, twoStartY = 0, twoPrevX = 0, twoPrevY = 0;
    static int32_t scrollAccX = 0, scrollAccY = 0;

    if (!lpThreshAbs) {
        nanoseconds_to_absolutetime(550ULL * 1000000ULL, &lpThreshAbs);
        nanoseconds_to_absolutetime(300ULL * 1000000ULL, &twoTapMaxAbs);
    }
    const uint64_t now = mach_absolute_time();

    auto sendRep = [&](uint8_t btn, uint16_t x, uint16_t y, int8_t wh, int8_t pan) -> bool {
        if (dev->send(btn, x, y, wh, pan) == kIOReturnSuccess) {
            curX = x; curY = y;
            return true;
        }
        __atomic_fetch_add(&tb321fu_ptr_errors, 1u, __ATOMIC_RELAXED);
        return false;
    };

    if (count == 0u) {
        if (leftDown) {
            if (sendRep(0u, curX, curY, 0, 0)) __atomic_fetch_add(&tb321fu_ptr_ups, 1u, __ATOMIC_RELAXED);
            leftDown = false;
        }
        if (twoActive && !twoScrolled && (now - twoStartAbs) <= twoTapMaxAbs) {
            const uint16_t rx = static_cast<uint16_t>(twoPrevX < 0 ? 0 : (twoPrevX > 32767 ? 32767 : twoPrevX));
            const uint16_t ry = static_cast<uint16_t>(twoPrevY < 0 ? 0 : (twoPrevY > 32767 ? 32767 : twoPrevY));
            sendRep(0u, rx, ry, 0, 0);
            IODelay(200);
            sendRep(2u, rx, ry, 0, 0);
            IODelay(200);
            sendRep(0u, rx, ry, 0, 0);
            __atomic_fetch_add(&tb321fu_ptr_rclicks, 1u, __ATOMIC_RELAXED);
        }
        primaryId = 0;
        dragUnlocked = false;
        waitLift = false;
        twoActive = false;
        twoScrolled = false;
        scrollAccX = scrollAccY = 0;
        return;
    }

    if (waitLift) return;

    // Two-or-more finger gesture: smooth vertical/horizontal scroll or quick 2-finger tap right-click
    if (count >= 2u) {
        if (leftDown) {
            if (sendRep(0u, curX, curY, 0, 0)) __atomic_fetch_add(&tb321fu_ptr_ups, 1u, __ATOMIC_RELAXED);
            leftDown = false;
        }
        primaryId = 0;
        dragUnlocked = false;
        const int32_t x0 = static_cast<int32_t>((static_cast<uint64_t>(xs[0]) * 32767u) / maxX);
        const int32_t y0 = static_cast<int32_t>((static_cast<uint64_t>(ys[0]) * 32767u) / maxY);
        const int32_t x1 = static_cast<int32_t>((static_cast<uint64_t>(xs[1]) * 32767u) / maxX);
        const int32_t y1 = static_cast<int32_t>((static_cast<uint64_t>(ys[1]) * 32767u) / maxY);
        const int32_t cx = (x0 + x1) / 2;
        const int32_t cy = (y0 + y1) / 2;
        if (!twoActive) {
            twoActive = true;
            twoScrolled = false;
            twoStartAbs = now;
            twoStartX = twoPrevX = cx;
            twoStartY = twoPrevY = cy;
            scrollAccX = scrollAccY = 0;
            return;
        }
        const int32_t dx = cx - twoPrevX;
        const int32_t dy = cy - twoPrevY;
        twoPrevX = cx; twoPrevY = cy;
        scrollAccX += dx;
        scrollAccY += dy;
        constexpr int32_t kStep = 140; // ~11 px on 2560-tall panel per scroll detent
        int32_t wh = scrollAccY / kStep;
        int32_t pan = -scrollAccX / kStep;
        if (wh != 0 || pan != 0) {
            scrollAccY -= wh * kStep;
            scrollAccX += pan * kStep;
            if (sendRep(0u, curX, curY, tbPtrClampI8(wh), tbPtrClampI8(pan))) {
                twoScrolled = true;
                __atomic_fetch_add(&tb321fu_ptr_scrolls, 1u, __ATOMIC_RELAXED);
            }
        } else if (tbPtrAbs(cx - twoStartX) > 360 || tbPtrAbs(cy - twoStartY) > 360) {
            twoScrolled = true;
        }
        return;
    }

    // Exiting 2-finger gesture back to 1 finger: wait for full lift ONLY if a scroll actually happened;
    // otherwise (brief edge palm/bounce) fall through cleanly into single-finger interaction.
    if (twoActive) {
        if (twoScrolled) {
            waitLift = true;
            return;
        }
        twoActive = false;
    }

    // Single-finger absolute pointer: warp -> crisp Left Down at (downX, downY) -> click-slop deadzone (~14 px)
    // so small UI buttons never turn into accidental drags -> smooth 120 Hz drag once finger moves >14 px.
    const uint16_t nx = static_cast<uint16_t>((static_cast<uint64_t>(xs[0]) * 32767u) / maxX);
    const uint16_t ny = static_cast<uint16_t>((static_cast<uint64_t>(ys[0]) * 32767u) / maxY);

    if (primaryId && ids[0] != primaryId) {
        if (leftDown) {
            if (sendRep(0u, curX, curY, 0, 0)) __atomic_fetch_add(&tb321fu_ptr_ups, 1u, __ATOMIC_RELAXED);
            leftDown = false;
        }
        primaryId = 0;
        dragUnlocked = false;
    }

    if (!primaryId) {
        if (sendRep(0u, nx, ny, 0, 0)) {
            IODelay(200);
            if (sendRep(1u, nx, ny, 0, 0)) {
                primaryId = ids[0];
                leftDown = true;
                dragUnlocked = false;
                downX = nx; downY = ny;
                downAbs = now;
                __atomic_fetch_add(&tb321fu_ptr_downs, 1u, __ATOMIC_RELAXED);
            }
        }
        return;
    }

    const int32_t moveX = tbPtrAbs(static_cast<int32_t>(nx) - static_cast<int32_t>(downX));
    const int32_t moveY = tbPtrAbs(static_cast<int32_t>(ny) - static_cast<int32_t>(downY));

    // Stationary long-press (>=550 ms within click-slop deadzone) -> Right Click
    if (leftDown && !dragUnlocked && (now - downAbs) >= lpThreshAbs && moveX < 280 && moveY < 280) {
        sendRep(0u, downX, downY, 0, 0);
        leftDown = false;
        IODelay(200);
        sendRep(2u, downX, downY, 0, 0);
        IODelay(200);
        sendRep(0u, downX, downY, 0, 0);
        __atomic_fetch_add(&tb321fu_ptr_rclicks, 1u, __ATOMIC_RELAXED);
        primaryId = 0;
        waitLift = true;
        return;
    }

    if (!dragUnlocked) {
        if (moveX < 280 && moveY < 280) {
            return; // Keep tap point steady for reliable macOS clicks on small targets
        }
        dragUnlocked = true;
    }

    if (nx != curX || ny != curY) {
        (void)sendRep(1u, nx, ny, 0, 0);
    }
}

#include "Tb321fuAlsHid.inc"
#endif
