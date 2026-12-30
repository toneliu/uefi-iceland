// SPDX-License-Identifier: BSD-2-Clause-Patent
// OnePlus Pad 3 Pro (OPD2513 / SM8850P) ESP dual-version fallback launcher (Phase 1B).
//
// Behavior:
//   - If no GPT "macos_esp" partition is present (stock unpartitioned tablet or RAM-only
//     fastboot boot), yields cleanly to BdsDxe + UniXNUDxe with zero side effects.
//   - If "macos_esp" IS present:
//       1. Cancels the 25s BDS fallback timer and pings Gunyah WDT via gIcelandMenuWdtProtocolGuid.
//       2. Reads macos_nvram boot_guard counters (optional; skipped if macos_nvram absent).
//       3. Tries \EFI\UniXNU\UniXNU.efi (primary) and \EFI\UniXNU\UniXNU.prev.efi (fallback)
//          according to boot_launcher_plan_for(Counts.launcher).
//       4. Falls back to the built-in FV UniXNU.efi if neither ESP copy starts.
//       5. Never writes PMIC SDAM2 (unverified offsets on SM8850P).
#include <Uefi.h>
#include <Guid/Gpt.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/IcelandMenuWdt.h>
#include <Protocol/PartitionInfo.h>

#include "BootHandoff.h"
#include "ErhaiGuardStore.h"

/* FILE_GUID of UniXNUPkg/Application/UniXNU/UniXNU.inf */
STATIC CONST EFI_GUID mEmbeddedManager = {
  0x9b665204, 0xa133, 0x47a2, { 0x93, 0x96, 0x9e, 0x2b, 0x37, 0x0a, 0x4e, 0x25 }
};

STATIC CONST CHAR16 *CONST mEspPaths[] = {
  L"\\EFI\\UniXNU\\UniXNU.efi",
  L"\\EFI\\UniXNU\\UniXNU.prev.efi",
};

STATIC BOOLEAN mCountedThisBoot = FALSE;

STATIC
VOID
NotifyWdt (
  VOID
  )
{
  ICELAND_MENU_WDT_PROTOCOL *Wdt = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (&gIcelandMenuWdtProtocolGuid, NULL, (VOID **)&Wdt)) && (Wdt != NULL)) {
    if (Wdt->CancelBdsTimer != NULL) {
      (VOID)Wdt->CancelBdsTimer ();
    }
    if (Wdt->KickGunyahWdt != NULL) {
      (VOID)Wdt->KickGunyahWdt ();
    }
  }
}

STATIC
EFI_HANDLE
FindMacosEsp (
  VOID
  )
{
  STATIC CONST EFI_GUID  EspType = EFI_PART_TYPE_EFI_SYSTEM_PART_GUID;
  STATIC CONST CHAR16    EspName[] = L"macos_esp";
  EFI_HANDLE            *Handles = NULL;
  UINTN                  Count = 0;
  EFI_HANDLE             Found = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
    return NULL;
  }
  for (UINTN i = 0; (i < Count) && (Found == NULL); ++i) {
    EFI_PARTITION_INFO_PROTOCOL *Info = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) &&
        (Info->Type == PARTITION_TYPE_GPT) &&
        CompareGuid (&Info->Info.Gpt.PartitionTypeGUID, &EspType) &&
        (StrnCmp (Info->Info.Gpt.PartitionName, EspName, ARRAY_SIZE (Info->Info.Gpt.PartitionName)) == 0))
    {
      Found = Handles[i];
    }
  }
  FreePool (Handles);
  return Found;
}

STATIC
VOID
NoteLauncherAttemptOnce (
  VOID
  )
{
  struct boot_guard_io Guard;
  if (!mCountedThisBoot && !EFI_ERROR (ErhaiGuardInit (&Guard))) {
    (VOID)boot_guard_note_launcher (&Guard);
    mCountedThisBoot = TRUE;
  }
}

STATIC
VOID
TryLaunchImage (
  IN EFI_HANDLE                Self,
  IN CONST CHAR16             *Name,
  IN EFI_DEVICE_PATH_PROTOCOL *Path OPTIONAL,
  IN VOID                     *Buffer OPTIONAL,
  IN UINTN                     Size,
  IN BOOLEAN                   CountAttempt
  )
{
  EFI_HANDLE  Image = NULL;
  EFI_STATUS  Status;

  Status = gBS->LoadImage (FALSE, Self, Path, Buffer, Size, &Image);
  if (EFI_ERROR (Status)) {
    if (Image != NULL) {
      gBS->UnloadImage (Image);
    }
    DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: %s load failed (%r)\n", Name, Status));
    return;
  }
  if (CountAttempt) {
    NoteLauncherAttemptOnce ();
  }
  DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: starting %s\n", Name));
  UINTN   ExitDataSize = 0;
  CHAR16 *ExitData = NULL;
  Status = gBS->StartImage (Image, &ExitDataSize, &ExitData);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }
  DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: %s returned (%r)\n", Name, Status));
}

EFI_STATUS
EFIAPI
IcelandLaunchEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  (VOID)SystemTable;
  EFI_HANDLE Esp = FindMacosEsp ();
  if (Esp == NULL) {
    DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: no macos_esp; yielding to BDS/UniXNUDxe\n"));
    return EFI_SUCCESS;
  }

  NotifyWdt ();

  struct boot_guard    Counts;
  struct boot_guard_io Guard;
  boot_guard_zero (&Counts);
  if (!EFI_ERROR (ErhaiGuardInit (&Guard))) {
    boot_guard_read (&Guard, &Counts);
    DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: macos_nvram guard launcher=%u boot_bin=%u macos=%u\n",
            (UINT32)Counts.launcher, (UINT32)Counts.boot_bin, (UINT32)Counts.macos));
  } else {
    DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: no macos_nvram; boot guard disabled\n"));
  }

  struct boot_launcher_plan Plan = boot_launcher_plan_for (Counts.launcher);
  for (UINTN i = 0; i < ARRAY_SIZE (mEspPaths); ++i) {
    BOOLEAN Allowed = (i == 0) ? (Plan.try_primary != 0) : (Plan.try_prev != 0);
    if (!Allowed) {
      DEBUG ((EFI_D_WARN, "ICELANDLAUNCH: %s skipped after repeated failures\n", mEspPaths[i]));
      continue;
    }
    EFI_DEVICE_PATH_PROTOCOL *Path = FileDevicePath (Esp, mEspPaths[i]);
    if (Path == NULL) {
      continue;
    }
    TryLaunchImage (ImageHandle, mEspPaths[i], Path, NULL, 0, TRUE);
    FreePool (Path);
  }

  VOID  *Buffer = NULL;
  UINTN  Size   = 0;
  if (!EFI_ERROR (GetSectionFromAnyFv (&mEmbeddedManager, EFI_SECTION_PE32, 0, &Buffer, &Size))) {
    TryLaunchImage (ImageHandle, L"Built-in UniXNU.efi", NULL, Buffer, Size, FALSE);
    FreePool (Buffer);
  }

  DEBUG ((EFI_D_ERROR, "ICELANDLAUNCH: no boot manager could start; cold-resetting in 5 s\n"));
  NotifyWdt ();
  gBS->Stall (5000000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  return EFI_DEVICE_ERROR;
}
