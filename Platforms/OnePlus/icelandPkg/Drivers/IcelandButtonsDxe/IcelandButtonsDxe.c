// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SPMI v8 observer physical button input driver for the OPD2513 (SM8850P) UEFI boot menu.
// Hardware addresses verified from UniXNU-iceland/package/power/IcelandButtonsProbe.cpp:
//   - arbiter@c400000 (qcom,canoe-spmi-pmic-arb, v8):
//       core=0x0c400000, chnl_map=0x0c403000, chnl_owner=0x0c42a000,
//       obsrvr=0x0c4c0000 (EE 0, stride 0x20), max_apids=8192
//   - pmk8850@0 pon_hlos@1300 (SID 0, PPID 0x013): bit 7 Power (active-high), bit 6 VolUp/RESIN (active-high)
//   - pmh0101@1 gpio6 (SID 1, PPID 0x18d): bit 0 VolDown (active-low)
#include <Uefi.h>
#include <Guid/ConsoleInDevice.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#include "ButtonsLogic.h"

#define ICELAND_SPMI_CORE_BASE       0x0C400000ULL
#define ICELAND_SPMI_CHNL_MAP_BASE   0x0C403000ULL
#define ICELAND_SPMI_CHNL_OWNER_BASE 0x0C42A000ULL
#define ICELAND_SPMI_OBSERVER_BASE   0x0C4C0000ULL

#define ICELAND_SPMI_MAX_APIDS       8192U
#define ICELAND_SPMI_MAP_BYTES       0x8000U
#define ICELAND_SPMI_OBSV_STRIDE     0x20U
#define ICELAND_SPMI_OBSV_CMD        0x00U
#define ICELAND_SPMI_OBSV_STATUS     0x08U
#define ICELAND_SPMI_OBSV_RDATA0     0x18U
#define ICELAND_SPMI_OP_EXT_READL    1U
#define ICELAND_SPMI_STATUS_DONE     0x01U
#define ICELAND_SPMI_STATUS_ERRORS   0x0EU
#define ICELAND_SPMI_EE              0U

#define ICELAND_PON_PPID             0x013U
#define ICELAND_VOLDOWN_PPID         0x18DU

#define PMIC_REG_PERPH_TYPE          0x04U
#define PMIC_REG_PERPH_SUBTYPE       0x05U
#define PMIC_REG_INT_RT_STS          0x10U

#define PMIC_TYPE_PON                0x01U
#define PMIC_SUBTYPE_PON_HLOS        0x09U
#define PMIC_TYPE_GPIO               0x10U

#define ICELAND_PON_POWER_BIT        0x80U
#define ICELAND_PON_VOL_UP_BIT       0x40U
#define ICELAND_GPIO_VOL_DOWN_BIT    0x01U

#define SPMI_POLL_LIMIT_US           1000U
#define BUTTON_POLL_100NS            (20ULL * 10000ULL)

#define KEY_QUEUE_CAP                16U
#define KEY_NOTIFY_CAP               8U

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH        Vendor;
  EFI_DEVICE_PATH_PROTOCOL  End;
} BUTTONS_DEVICE_PATH;
#pragma pack()

STATIC BUTTONS_DEVICE_PATH mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0x2513b771, 0x8850, 0x4d3a, { 0x9b, 0x61, 0x69, 0x63, 0x65, 0x62, 0x74, 0x6e } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC CONST struct erhai_btn_board mBoardConfig = {
  ICELAND_PON_POWER_BIT,
  ICELAND_PON_VOL_UP_BIT,
  0x00U,
  ICELAND_GPIO_VOL_DOWN_BIT,
  0x00U
};

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL     mInput;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  mInputEx;
STATIC EFI_HANDLE                         mHandle;
STATIC EFI_EVENT                          mPollEvent;
STATIC EFI_EVENT                          mExitBsEvent;
STATIC UINT16                             mPonApid;
STATIC UINT16                             mGpioApid;
STATIC BOOLEAN                            mHasGpio;
STATIC struct erhai_btn_state             mBtnState;
STATIC EFI_INPUT_KEY                      mQueue[KEY_QUEUE_CAP];
STATIC UINTN                              mHead;
STATIC UINTN                              mTail;
STATIC volatile BOOLEAN                   mStopped;

STATIC struct {
  EFI_KEY_DATA             Key;
  EFI_KEY_NOTIFY_FUNCTION  Function;
} mNotifies[KEY_NOTIFY_CAP];

STATIC
EFI_STATUS
FindEe0ApidV8 (
  IN  UINT16  Ppid,
  IN  UINT32  Count,
  OUT UINT16  *OutApid
  )
{
  for (UINT32 i = 0; i < Count; ++i) {
    UINT32 Map = MmioRead32 (ICELAND_SPMI_CHNL_MAP_BASE + 4U * i);
    if ((Map & 0x80000000U) == 0U) {
      continue;
    }
    if ((Map & 0x1FFFU) != Ppid) {
      continue;
    }
    UINT32 Owner = MmioRead32 (ICELAND_SPMI_CHNL_OWNER_BASE + 4U * i) & 0x7U;
    if (Owner == ICELAND_SPMI_EE) {
      *OutApid = (UINT16)i;
      return EFI_SUCCESS;
    }
  }
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
SpmiObserverRead8 (
  IN  UINT16  Apid,
  IN  UINT8   Reg,
  OUT UINT8   *Value
  )
{
  if (Apid >= ICELAND_SPMI_MAX_APIDS) {
    return EFI_INVALID_PARAMETER;
  }
  UINTN Channel = ICELAND_SPMI_OBSERVER_BASE + (UINTN)ICELAND_SPMI_OBSV_STRIDE * Apid;
  MmioWrite32 (Channel + ICELAND_SPMI_OBSV_CMD, (ICELAND_SPMI_OP_EXT_READL << 27) | ((UINT32)Reg << 4));
  for (UINTN us = 0; us < SPMI_POLL_LIMIT_US; ++us) {
    UINT32 Status = MmioRead32 (Channel + ICELAND_SPMI_OBSV_STATUS);
    if ((Status & ICELAND_SPMI_STATUS_DONE) != 0U) {
      if ((Status & ICELAND_SPMI_STATUS_ERRORS) != 0U) {
        return EFI_DEVICE_ERROR;
      }
      *Value = (UINT8)(MmioRead32 (Channel + ICELAND_SPMI_OBSV_RDATA0) & 0xFFU);
      return EFI_SUCCESS;
    }
    gBS->Stall (1);
  }
  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
SampleHardwareKeys (
  OUT UINT8  *OutKeys
  )
{
  UINT8       Pon = 0;
  UINT8       Gpio = 0xFFU;
  EFI_STATUS  Status;

  Status = SpmiObserverRead8 (mPonApid, PMIC_REG_INT_RT_STS, &Pon);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (mHasGpio) {
    EFI_STATUS GpioSt = SpmiObserverRead8 (mGpioApid, PMIC_REG_INT_RT_STS, &Gpio);
    if (EFI_ERROR (GpioSt)) {
      Gpio = 0xFFU;
    }
  }
  *OutKeys = erhai_buttons_decode (Pon, Gpio, &mBoardConfig);
  return EFI_SUCCESS;
}

STATIC
VOID
PushKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  UINTN Next = (mHead + 1U) % KEY_QUEUE_CAP;
  if (Next == mTail) {
    mTail = (mTail + 1U) % KEY_QUEUE_CAP;
  }
  mQueue[mHead].ScanCode    = ScanCode;
  mQueue[mHead].UnicodeChar = UnicodeChar;
  mHead                     = Next;
  gBS->SignalEvent (mInput.WaitForKey);

  EFI_KEY_DATA Data;
  ZeroMem (&Data, sizeof (Data));
  Data.Key.ScanCode    = ScanCode;
  Data.Key.UnicodeChar = UnicodeChar;
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
    if ((mNotifies[i].Function != NULL) &&
        (mNotifies[i].Key.Key.ScanCode == ScanCode) &&
        (mNotifies[i].Key.Key.UnicodeChar == UnicodeChar))
    {
      mNotifies[i].Function (&Data);
    }
  }
}

STATIC
VOID
EFIAPI
PollButtons (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  if (mStopped) {
    return;
  }
  UINT8 Keys = 0;
  if (EFI_ERROR (SampleHardwareKeys (&Keys))) {
    mStopped = TRUE;
    gBS->SetTimer (mPollEvent, TimerCancel, 0);
    return;
  }
  enum erhai_btn_event Ev = erhai_buttons_step (&mBtnState, Keys);
  switch (Ev) {
    case ERHAI_BTN_EVENT_UP:
      PushKey (SCAN_UP, 0);
      break;
    case ERHAI_BTN_EVENT_DOWN:
      PushKey (SCAN_DOWN, 0);
      break;
    case ERHAI_BTN_EVENT_ENTER:
      PushKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
      break;
    case ERHAI_BTN_EVENT_ESC:
      PushKey (SCAN_ESC, 0);
      break;
    default:
      break;
  }
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Event;
  (VOID)Context;
  mStopped = TRUE;
  if (mPollEvent != NULL) {
    gBS->SetTimer (mPollEvent, TimerCancel, 0);
  }
}

STATIC
VOID
EFIAPI
WaitForKeyCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  (VOID)Context;
  if (mTail != mHead) {
    gBS->SignalEvent (Event);
  }
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  (VOID)ExtendedVerification;
  if (This != &mInput) {
    return EFI_INVALID_PARAMETER;
  }
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  mHead = 0;
  mTail = 0;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  if ((This != &mInput) || (Key == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mTail == mHead) {
    gBS->RestoreTPL (OldTpl);
    return EFI_NOT_READY;
  }
  *Key  = mQueue[mTail];
  mTail = (mTail + 1U) % KEY_QUEUE_CAP;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  if (This != &mInputEx) {
    return EFI_INVALID_PARAMETER;
  }
  return ButtonsReset (&mInput, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  if ((This != &mInputEx) || (KeyData == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  ZeroMem (KeyData, sizeof (*KeyData));
  return ButtonsReadKeyStroke (&mInput, &KeyData->Key);
}

STATIC
EFI_STATUS
EFIAPI
ButtonsSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  if ((This != &mInputEx) || (KeyToggleState == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  return EFI_UNSUPPORTED;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  if ((This != &mInputEx) || (KeyData == NULL) || (KeyNotificationFunction == NULL) || (NotifyHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  *NotifyHandle  = NULL;
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  EFI_STATUS Status = EFI_OUT_OF_RESOURCES;
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
    if (mNotifies[i].Function == NULL) {
      mNotifies[i].Key      = *KeyData;
      mNotifies[i].Function = KeyNotificationFunction;
      *NotifyHandle         = &mNotifies[i];
      Status                = EFI_SUCCESS;
      break;
    }
  }
  gBS->RestoreTPL (OldTpl);
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  if ((This != &mInputEx) || (NotificationHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  EFI_STATUS Status = EFI_INVALID_PARAMETER;
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
    if ((&mNotifies[i] == NotificationHandle) && (mNotifies[i].Function != NULL)) {
      ZeroMem (&mNotifies[i], sizeof (mNotifies[i]));
      Status = EFI_SUCCESS;
      break;
    }
  }
  gBS->RestoreTPL (OldTpl);
  return Status;
}

EFI_STATUS
EFIAPI
IcelandButtonsEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  (VOID)ImageHandle;
  UINT32 Version = MmioRead32 (ICELAND_SPMI_CORE_BASE);
  UINT32 Count   = MmioRead32 (ICELAND_SPMI_CORE_BASE + 4U) & 0x1FFFU;
  if (((Version >> 28) != 8U) || (Count == 0U) || (Count > ICELAND_SPMI_MAX_APIDS) || (Count * 4U > ICELAND_SPMI_MAP_BYTES)) {
    DEBUG ((EFI_D_ERROR, "ICELANDBTN: unexpected SPMI arbiter ver=0x%08x apids=%u\n", Version, Count));
    return EFI_UNSUPPORTED;
  }

  EFI_STATUS Status = FindEe0ApidV8 (ICELAND_PON_PPID, Count, &mPonApid);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "ICELANDBTN: PON PPID 0x%03x not found on EE0: %r\n", ICELAND_PON_PPID, Status));
    return Status;
  }

  UINT8 PType = 0, PSub = 0;
  Status = SpmiObserverRead8 (mPonApid, PMIC_REG_PERPH_TYPE, &PType);
  if (!EFI_ERROR (Status)) {
    Status = SpmiObserverRead8 (mPonApid, PMIC_REG_PERPH_SUBTYPE, &PSub);
  }
  if (EFI_ERROR (Status) || (PType != PMIC_TYPE_PON) || (PSub != PMIC_SUBTYPE_PON_HLOS)) {
    DEBUG ((EFI_D_ERROR, "ICELANDBTN: PON identity mismatch type=0x%02x sub=0x%02x (%r)\n", PType, PSub, Status));
    return EFI_DEVICE_ERROR;
  }

  mHasGpio = FALSE;
  if (!EFI_ERROR (FindEe0ApidV8 (ICELAND_VOLDOWN_PPID, Count, &mGpioApid))) {
    UINT8 GType = 0;
    if (!EFI_ERROR (SpmiObserverRead8 (mGpioApid, PMIC_REG_PERPH_TYPE, &GType)) && (GType == PMIC_TYPE_GPIO)) {
      mHasGpio = TRUE;
    } else {
      DEBUG ((EFI_D_WARN, "ICELANDBTN: GPIO PPID 0x%03x type=0x%02x unexpected; VolDown disabled\n", ICELAND_VOLDOWN_PPID, GType));
    }
  } else {
    DEBUG ((EFI_D_WARN, "ICELANDBTN: VolDown PPID 0x%03x not found on EE0; continuing with PON keys only\n", ICELAND_VOLDOWN_PPID));
  }

  UINT8 Initial = 0;
  Status = SampleHardwareKeys (&Initial);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  erhai_buttons_init (&mBtnState, Initial);

  mInput.Reset                 = ButtonsReset;
  mInput.ReadKeyStroke         = ButtonsReadKeyStroke;
  mInputEx.Reset               = ButtonsResetEx;
  mInputEx.ReadKeyStrokeEx     = ButtonsReadKeyStrokeEx;
  mInputEx.SetState            = ButtonsSetState;
  mInputEx.RegisterKeyNotify   = ButtonsRegisterKeyNotify;
  mInputEx.UnregisterKeyNotify = ButtonsUnregisterKeyNotify;

  Status = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, WaitForKeyCallback, NULL, &mInput.WaitForKey);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mInputEx.WaitForKeyEx = mInput.WaitForKey;

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gEfiSimpleTextInProtocolGuid, &mInput,
                  &gEfiSimpleTextInputExProtocolGuid, &mInputEx,
                  &gEfiConsoleInDeviceGuid, NULL,
                  &gEfiDevicePathProtocolGuid, &mDevicePath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (mInput.WaitForKey);
    return Status;
  }

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, PollButtons, NULL, &mPollEvent);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mPollEvent, TimerPeriodic, BUTTON_POLL_100NS);
  }
  if (EFI_ERROR (Status)) {
    if (mPollEvent != NULL) {
      gBS->CloseEvent (mPollEvent);
    }
    gBS->UninstallMultipleProtocolInterfaces (
           mHandle,
           &gEfiSimpleTextInProtocolGuid, &mInput,
           &gEfiSimpleTextInputExProtocolGuid, &mInputEx,
           &gEfiConsoleInDeviceGuid, NULL,
           &gEfiDevicePathProtocolGuid, &mDevicePath,
           NULL
           );
    gBS->CloseEvent (mInput.WaitForKey);
    return Status;
  }

  gBS->CreateEvent (EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_NOTIFY, OnExitBootServices, NULL, &mExitBsEvent);
  gBS->ConnectController (mHandle, NULL, NULL, TRUE);

  if (SystemTable->ConIn == NULL) {
    SystemTable->ConsoleInHandle = mHandle;
    SystemTable->ConIn           = &mInput;
    SystemTable->Hdr.CRC32       = 0;
    gBS->CalculateCrc32 (&SystemTable->Hdr, SystemTable->Hdr.HeaderSize, &SystemTable->Hdr.CRC32);
  }

  DEBUG ((
    EFI_D_WARN,
    "ICELANDBTN: READY SPMI v8 ver=0x%08x apids=%u pon=%u voldown=%d\n",
    Version, Count, mPonApid, mHasGpio ? (INT32)mGpioApid : -1
    ));
  return EFI_SUCCESS;
}
