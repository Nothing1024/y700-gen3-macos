// SPDX-License-Identifier: MIT
#ifndef TB321FU_BOOT_GUARD_H
#define TB321FU_BOOT_GUARD_H

#include <Base.h>

#define TB_WDT_CONTROL     0x86000005ULL
#define TB_WDT_STATUS      0x86000006ULL
#define TB_WDT_PET         0x86000007ULL
#define TB_WDT_SET_TIME    0x86000008ULL
#define TB_WDT_NO_CHANGE   0xFFFFULL
#define TB_WDT_DISABLE     0ULL
#define TB_WDT_ENABLE      3ULL
#define TB_WDT_BARK_MS     45000ULL
#define TB_WDT_BITE_MS     60000ULL

#define TB_PSCI_RESET      0x84000009ULL

STATIC inline INT64
Tb321fuSmcCall (
  IN  UINT64  Function,
  IN  UINT64  Arg1,
  IN  UINT64  Arg2,
  OUT UINT64  *Out1 OPTIONAL
  )
{
  register UINT64  X0 __asm__ ("x0") = Function;
  register UINT64  X1 __asm__ ("x1") = Arg1;
  register UINT64  X2 __asm__ ("x2") = Arg2;
  register UINT64  X3 __asm__ ("x3") = 0;

  __asm__ volatile (
    "smc #0"
    : "+r" (X0), "+r" (X1), "+r" (X2), "+r" (X3)
    :
    : "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
      "x12", "x13", "x14", "x15", "x16", "x17"
  );
  if (Out1 != NULL) {
    *Out1 = X1;
  }
  return (INT64)X0;
}

STATIC inline UINT64
Tb321fuTicks (VOID)
{
  UINT64  Value;
  __asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r" (Value));
  return Value;
}

STATIC inline UINT64
Tb321fuFrequency (VOID)
{
  UINT64  Value;
  __asm__ volatile ("mrs %0, cntfrq_el0" : "=r" (Value));
  return Value;
}

#endif
