// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <Base.h>
#include <Library/PlatformSecLib.h>
#include <Library/DebugLib.h>
#include "../../Include/Tb321fuBootGuard.h"
#include "../MemoryMapLib/Tb321fuMemoryMap.h"

extern UINT64 gSecEntryArg0;

STATIC VOID
SecStripe (
  IN UINT32  RowStart,
  IN UINT32  Rows,
  IN UINT32  Color
  )
{
  volatile UINT32  *Fb = (volatile UINT32 *)(UINTN)0xD5100000ULL;
  for (UINT32 y = RowStart; y < RowStart + Rows; ++y) {
    volatile UINT32  *Row = Fb + (UINTN)y * 1600U;
    for (UINT32 x = 0; x < 1600U; ++x) {
      Row[x] = Color;
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

VOID
PlatformInitialize (
  VOID
  )
{
  /* Visual Checkpoint 1 (Blue): Entered TB321FU SEC PlatformInitialize */
  SecStripe (0, 20, 0x002563EB);

  /*
   * 1. Arm Gunyah virtual hardware watchdog (verified on TB321FU Stage 1A).
   *    Guarantees automatic hardware reset if anything stalls in SEC/DXE/BDS.
   */
  UINT64 StatusBits = 0;
  INT64  StRc  = Tb321fuSmcCall (TB_WDT_STATUS, 0, 0, &StatusBits);
  INT64  Bark  = -1;
  INT64  Bite  = -1;
  INT64  En    = -1;

  if (StRc == 0) {
    Tb321fuSmcCall (TB_WDT_CONTROL, TB_WDT_DISABLE, 0, NULL);
    Bark = Tb321fuSmcCall (TB_WDT_SET_TIME, TB_WDT_BARK_MS, TB_WDT_NO_CHANGE, NULL);
    Bite = Tb321fuSmcCall (TB_WDT_SET_TIME, TB_WDT_NO_CHANGE, TB_WDT_BITE_MS, NULL);
    if (Bark == 0 && Bite == 0) {
      En = Tb321fuSmcCall (TB_WDT_CONTROL, TB_WDT_ENABLE, 0, NULL);
      if (En == 0) {
        Tb321fuSmcCall (TB_WDT_PET, 0, 0, NULL);
      }
    }
  }

  /* Visual Checkpoint 2 (Cyan): Gunyah WDT armed */
  SecStripe (20, 20, 0x0006B6D4);

  /*
   * 2. Build dynamic TB321FU memory map from live ABL FDT at x0 (0xB7408000).
   *    Note: On SM8650 (Lanai) under Gunyah, do NOT call ArmSmmuDetach() on raw
   *    0x15000000 SMMU registers (hypervisor-protected, same as qvanise).
   */
  Tb321fuPrepareMemoryMap ((CONST VOID *)(UINTN)gSecEntryArg0);

  /* Visual Checkpoint 3 (Green): MemoryMap ready, entering SecMain */
  SecStripe (40, 20, 0x0022C55E);
}
