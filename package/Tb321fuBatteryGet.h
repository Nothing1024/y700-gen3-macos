// SPDX-License-Identifier: BSD-2-Clause-Patent
// GET only. Field numbers match the battery_prop_map, usb_prop_map and
// enums in the TB321FU 1.5.10.184 qti_battery_charger kernel module.
#ifndef TB321FU_BATTERY_GET_H
#define TB321FU_BATTERY_GET_H
#include <stdint.h>
#include <stddef.h>

enum Tb321fuField {
    TbStatus, TbPresent, TbCapacity, TbVoltage, TbOnline, TbTemperature, TbCurrent,
    TbCycleCount, TbDesignCap, TbFullCap, TbFields
};
enum { TbBatteryOwner=32778u, TbBatteryGet=0x30u, TbUsbGet=0x32u, TbMessage=24u };
typedef struct {
    int32_t values[TbFields];
    uint32_t valid;
} Tb321fuBatteryReading;

static inline unsigned tb321fu_battery_property(unsigned index) {
    const uint8_t fields[TbFields]={0,2,4,7,0,12,9,15,16,17};
    return index<TbFields ? fields[index] : 0xffu;
}
static inline uint32_t tb321fu_battery_word(const uint8_t *p) {
    return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);
}
static inline unsigned tb321fu_battery_get(uint8_t *out,unsigned index) {
    if (!out || index>=TbFields) return 0;
    const uint32_t words[]={TbBatteryOwner,1u,index==TbOnline?TbUsbGet:TbBatteryGet,
                            0u,tb321fu_battery_property(index),0u};
    for (unsigned i=0;i<TbMessage;++i) out[i]=(uint8_t)(words[i/4]>>((i%4)*8));
    return TbMessage;
}
// 0 = unrelated, malformed or late response, -1 = firmware rejected GET.
static inline int tb321fu_battery_receive(Tb321fuBatteryReading *r,unsigned index,const uint8_t *data,unsigned n) {
    if (!r || index>=TbFields || !data || n!=TbMessage ||
        tb321fu_battery_word(data)!=TbBatteryOwner || tb321fu_battery_word(data+4)!=1 ||
        tb321fu_battery_word(data+8)!=(index==TbOnline?TbUsbGet:TbBatteryGet) ||
        tb321fu_battery_word(data+12)!=tb321fu_battery_property(index)) return 0;
    if (tb321fu_battery_word(data+20)) return -1;
    r->values[index]=(int32_t)tb321fu_battery_word(data+16);
    r->valid|=1u<<index;
    return 1;
}
static inline int tb321fu_battery_percent(const Tb321fuBatteryReading *r) {
    const unsigned required=(1u<<TbStatus)|(1u<<TbPresent)|(1u<<TbCapacity)|(1u<<TbVoltage)|(1u<<TbOnline);
    if (!r || (r->valid&required)!=required || r->values[TbPresent]!=1 ||
        r->values[TbCapacity]<0 || r->values[TbCapacity]>10000 ||
        r->values[TbVoltage]<2000000 || r->values[TbVoltage]>10000000 ||
        r->values[TbStatus]<1 || r->values[TbStatus]>4 ||
        r->values[TbOnline]<0 || r->values[TbOnline]>1 ||
        (r->values[TbStatus]==1 && !r->values[TbOnline])) return -1;
    return (r->values[TbCapacity]+50)/100;
}
#endif
