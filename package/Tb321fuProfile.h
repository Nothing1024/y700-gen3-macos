// SPDX-License-Identifier: BSD-2-Clause-Patent
// The explicit desktop profile shares one authenticated DSP across motion and
// the GET-only battery client. Any standalone hardware option conflicts.
// Standalone profiles retain their timed guards and cannot enable each other.
#pragma once
#include <pexpert/pexpert.h>
static inline bool tb321fu_desktop_usb(void) {
#if defined(TB321FU_LPASS) && defined(TB321FU_DESKTOP_USB)
    unsigned value=0,seconds=0;
    return PE_parse_boot_argn("tb321fu-desktop",&value,sizeof value) && value==2 &&
           PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof seconds) &&
           seconds>=150 && seconds<=180;
#else
    return false;
#endif
}
static inline bool tb321fu_desktop_direct(void) {
#if defined(TB321FU_LPASS) && !defined(TB321FU_DESKTOP_USB)
    unsigned value=0,seconds=0,hz=0;
    return PE_parse_boot_argn("tb321fu-desktop",&value,sizeof value) && value==4 &&
           PE_parse_boot_argn("vsync",&hz,sizeof hz) && hz==120 &&
           (!PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof seconds) || seconds==600);
#else
    return false;
#endif
}
static inline bool tb321fu_desktop_scanout(void) {
#if defined(TB321FU_LPASS) && !defined(TB321FU_DESKTOP_USB)
    unsigned value=0,seconds=0,hz=0;
    return PE_parse_boot_argn("tb321fu-desktop",&value,sizeof value) && value==3 &&
           PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof seconds) &&
           PE_parse_boot_argn("vsync",&hz,sizeof hz) && hz==120 &&
           seconds>=150 && seconds<=300;
#else
    return false;
#endif
}
static inline bool tb321fu_desktop(void) {
#if defined(TB321FU_LPASS)
    unsigned index=0,ignored=0;
    if(!PE_parse_boot_argn("tb321fu-desktop",&index,sizeof index) || (index!=1 && !tb321fu_desktop_usb() && !tb321fu_desktop_scanout() && !tb321fu_desktop_direct()))return false;
    return !PE_parse_boot_argn("tb-dpu",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-wcn",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-spf",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-dsp",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-imu",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-bat",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-usb",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb-bt",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb321fu-vm-diag",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb321fu-exc-diag",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("adsp-fw",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("sensor-trace",&ignored,sizeof ignored) &&
           !PE_parse_boot_argn("tb321fu-bl",&ignored,sizeof ignored);
#else
    return false;
#endif
}
static inline unsigned tb321fu_setting(const char *flag,unsigned integrated) {
    if(tb321fu_desktop())return integrated;
    unsigned value=0;
    PE_parse_boot_argn(flag,&value,sizeof value);
    return value;
}
static inline bool tb321fu_dsp_duration(unsigned seconds) {
    return seconds>=85 || (!seconds && tb321fu_desktop());
}

// Only the dedicated, named 600-second display trial has an owner cache.
static inline bool tb321fu_display_job_allowed(void) {
#if defined(TB321FU_CA_JOB_TEST)
    unsigned seconds=0,id=0;
    return tb321fu_desktop_direct() && tb321fu_desktop() &&
           PE_parse_boot_argn("tb321fu-capture-sec",&seconds,sizeof seconds) && seconds==600 &&
           PE_parse_boot_argn("tb321fu-sample",&id,sizeof id) && id==TB321FU_CA_JOB_TEST;
#else
    return false;
#endif
}
