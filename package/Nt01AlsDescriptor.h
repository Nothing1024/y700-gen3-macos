#pragma once
#include <stdint.h>

#if defined(__APPLE__)
#define NT01_ALS_CONST __attribute__((section("__DATA_CONST,__const")))
#else
#define NT01_ALS_CONST
#endif
// Independent unnumbered input (four bytes) and feature (status byte plus a little-endian 16-bit interval).
static const uint8_t nt01AlsDescriptor[] NT01_ALS_CONST = {
    5,0x20,9,0x41,0xa1,1, // Primary application matched by AppleUSBALSService
    0x06,0x00,0xff,9,4,0xa1,0, // Physical collection for the built-in display ALS
    5,0x20,                 // Measurements and controls use the Sensors page
    0x15,0,0x27,0xff,0xff,0xff,0x7f,    // Logical range 0..INT32_MAX
    0x35,0,0x47,0xff,0xff,0xff,0x7f,    // Identical physical range
    0x55,0x0d,0x75,32,0x95,1,0x0a,0xd1,0x04,0x81,2, // Illuminance, exponent -3
    0x15,0,0x25,1,0x35,0,0x45,1,0x55,0,0x75,1,0x95,1,
    0x0a,0x30,0x08,0xb1,2, // Integrated
    0x0a,0x01,0x08,0xb1,2, // Ready
    0x0a,0x40,0x08,0xb1,2, // No Events
    0x0a,0x41,0x08,0xb1,2, // All Events
    0x75,4,0xb1,3, // Constant padding for the status byte
    0x26,0xe8,3,0x46,0xe8,3,0x75,16,0x0a,0x0e,3,0xb1,2, // Report Interval, 0..1000 ms
    0xc0,0xc0
};
enum { nt01AlsIntegrated=1, nt01AlsReady=2, nt01AlsNoEvents=4, nt01AlsAllEvents=8 };
static inline uint8_t nt01AlsFeature(int ready, int enabled) {
    return nt01AlsIntegrated | (ready ? nt01AlsReady : 0) | (enabled ? nt01AlsAllEvents : nt01AlsNoEvents);
}
// A plugin transaction sets one reporting selector and clears the others.
// Integrated and Ready are owned by the device; writes cannot change them.
static inline int nt01AlsReportingMode(uint8_t feature) {
    switch (feature & (nt01AlsNoEvents|nt01AlsAllEvents)) {
        case nt01AlsAllEvents: return 1;
        case nt01AlsNoEvents: return 0;
        default: return -1;
    }
}
#undef NT01_ALS_CONST

enum { nt01AlsDefaultIntervalMs=100, nt01AlsMaxIntervalMs=1000 };
static inline unsigned nt01AlsEffectiveInterval(unsigned requested) {
    return requested ? requested : nt01AlsDefaultIntervalMs;
}
