// SPDX-License-Identifier: MIT
#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Guid/EventGroup.h>
#include "../../Include/Tb321fuBootGuard.h"

STATIC EFI_EVENT  mPingEvent;
STATIC UINT64     mDeadline;

STATIC VOID EFIAPI
PingWatchdog (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (Tb321fuTicks () < mDeadline) {
    Tb321fuSmcCall (TB_WDT_PET, 0, 0, NULL);
  } else {
    /* Budget elapsed: stop petting & trigger clean PSCI reset back to Android */
    gBS->SetTimer (mPingEvent, TimerCancel, 0);
    DEBUG ((DEBUG_ERROR, "TB321FU guard: firmware budget elapsed, issuing PSCI reset\n"));
    Tb321fuSmcCall (TB_PSCI_RESET, 0, 0, NULL);
  }
}

STATIC VOID EFIAPI
HandOffWatchdog (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->SetTimer (mPingEvent, TimerCancel, 0);
  Tb321fuSmcCall (TB_WDT_PET, 0, 0, NULL);
}

EFI_STATUS EFIAPI
Tb321fuBootGuardDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_EVENT   ExitEvent;
  EFI_STATUS  Status;
  UINT64      Frequency;

  Frequency = Tb321fuFrequency ();
  if ((Frequency == 0) || (Tb321fuSmcCall (TB_WDT_STATUS, 0, 0, NULL) != 0)) {
    return EFI_UNSUPPORTED;
  }

  /* 90-second interactive firmware budget; auto-resets cleanly if unattended */
  mDeadline = Tb321fuTicks () + Frequency * 90ULL;

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  PingWatchdog,
                  NULL,
                  &mPingEvent
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  HandOffWatchdog,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &ExitEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mPingEvent);
    return Status;
  }

  Tb321fuSmcCall (TB_WDT_PET, 0, 0, NULL);
  Status = gBS->SetTimer (mPingEvent, TimerPeriodic, 20000000ULL); /* 2 s */
  DEBUG ((DEBUG_ERROR, "TB321FU guard: DXE pet=2s budget=90s status=%r\n", Status));
  return Status;
}
