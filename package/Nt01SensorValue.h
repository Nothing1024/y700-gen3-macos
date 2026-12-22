// Fixed-point conversion of DSP IEEE binary32 samples, without kernel FP.
// The ratio gives output report counts per input unit.
#pragma once
#include <stdint.h>
static inline int32_t nt01_sensor_scaled(uint32_t bits, uint32_t numerator, uint32_t denominator)
{
    uint32_t exponent=(bits>>23)&255;
    if (!exponent || exponent==255 || !denominator) return 0;
    uint64_t value=(uint64_t)((bits & 0x7fffff)|0x800000)*numerator;
    int shift=(int)exponent-150;
    if (shift>=0) {
        if (shift>=32 || value>((uint64_t)INT32_MAX*denominator>>shift))
            return (bits>>31)?-INT32_MAX:INT32_MAX;
        value<<=shift;
    } else {
        unsigned right=(unsigned)-shift;
        if (right>=63 || denominator>(UINT64_MAX>>right)) return 0;
        uint64_t divisor=(uint64_t)denominator<<right;
        uint64_t rounded=value/divisor + (value%divisor >= (divisor>>1)+(divisor&1));
        value=rounded; denominator=1;
    }
    value/=denominator;
    if (value>INT32_MAX) value=INT32_MAX;
    return bits>>31?-(int32_t)value:(int32_t)value;
}
