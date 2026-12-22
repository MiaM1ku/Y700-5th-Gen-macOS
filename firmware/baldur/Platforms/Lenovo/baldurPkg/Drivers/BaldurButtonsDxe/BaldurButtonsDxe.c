// SPDX-License-Identifier: BSD-2-Clause-Patent
// Physical button input driver (Volume Up / Volume Down / Power) for
// Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850 / kaanapali) UEFI menu.
//
// Hardware facts verified from live baldur-live-fdt.dts:
//   - Power key (KPDPWR): PMIC pon_hlos@1300 (SPMI v8 SID 0, periph 0x13 -> PPID 0x013),
//                         INT_RT_STS (reg 0x10) bit 7 (0x80), active-high
//   - Volume Down (RESIN): PMIC pon_hlos@1300 (PPID 0x013),
//                          INT_RT_STS (reg 0x10) bit 6 (0x40), active-high
//   - Volume Up (gpio_keys): SoC TLMM (0x0F000000) GPIO 101 (+0x65004), bit 0 active-low
//   - SM8850 SPMI Arbiter v8:
//       core     = 0x0C400000 (ver +0x00, feat +0x04: max_apids = feat & 0x1FFF)
//       chnl_map = 0x0C403000 (stride 4, v8 ppid = val & 0xFFF)
//       owner    = 0x0C42A000 (stride 4, ee = val & 0x7)
//       observer = 0x0C4C0000 (stride 0x20: cmd +0x00, status +0x08, rdata0 +0x18)
#include <Uefi.h>
#include <Guid/ConsoleInDevice.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

#define BALDUR_SPMI_CORE      0x0C400000ULL
#define BALDUR_SPMI_MAP       0x0C403000ULL
#define BALDUR_SPMI_OWNER     0x0C42A000ULL
#define BALDUR_SPMI_OBSERVER  0x0C4C0000ULL
#define BALDUR_SPMI_MAX_APIDS 4096U
#define SPMI_OBSV_STRIDE      0x20ULL
#define SPMI_OBSV_CMD         0x00U
#define SPMI_OBSV_STATUS      0x08U
#define SPMI_OBSV_RDATA0      0x18U
#define SPMI_OP_EXT_READL     1U
#define SPMI_STATUS_DONE      0x01U
#define SPMI_STATUS_ERRORS    0x0EU
#define SPMI_POLL_LIMIT_US    1000U

#define BALDUR_PON_PPID       0x013U
#define PMIC_REG_INT_RT_STS   0x10U
#define PON_BIT_KPDPWR        0x80U
#define PON_BIT_RESIN         0x40U

#define BALDUR_TLMM_BASE      0x0F100000ULL
#define BALDUR_VOL_UP_GPIO    101ULL
#define TLMM_GPIO_IN_OUT_OFF  0x04ULL

#define BUTTON_POLL_100NS     (20ULL * 10000ULL)  // 20 ms
#define BTN_DEBOUNCE_SAMPLES  2U                  // 40 ms
#define BTN_POWER_HOLD_TICKS  50U                 // 1.0 s

#define BTN_POWER             0x01U
#define BTN_VOL_UP            0x02U
#define BTN_VOL_DOWN          0x04U
#define BTN_VOL_BOTH          (BTN_VOL_UP | BTN_VOL_DOWN)

#define KEY_QUEUE_CAP         16U
#define KEY_NOTIFY_CAP        8U

typedef enum {
  BTN_EVENT_NONE  = 0,
  BTN_EVENT_UP    = 1,
  BTN_EVENT_DOWN  = 2,
  BTN_EVENT_ENTER = 3,
  BTN_EVENT_ESC   = 4
} BALDUR_BTN_EVENT;

typedef struct {
  UINT8   Stable;
  UINT8   Candidate;
  UINT8   Samples;
  UINT8   PowerArmed;
  UINT8   EscapeChord;
  UINT32  PowerTicks;
} BALDUR_BTN_STATE;

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH       Vendor;
  EFI_DEVICE_PATH_PROTOCOL End;
} BALDUR_BUTTONS_DEVICE_PATH;
#pragma pack()

STATIC BALDUR_BUTTONS_DEVICE_PATH mDevicePath = {
  {
    { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } },
    { 0x5b323f10, 0x7a2e, 0x4d1f, { 0x9e, 0x20, 0x62, 0x61, 0x6c, 0x64, 0x75, 0x72 } }
  },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } }
};

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL    mInput;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL mInputEx;
STATIC EFI_HANDLE                        mHandle;
STATIC EFI_EVENT                         mPollEvent;
STATIC EFI_EVENT                         mExitBsEvent;
STATIC BOOLEAN                           mHasPon;
STATIC UINT16                            mPonApid;
STATIC UINT32                            mMaxApids;
STATIC BALDUR_BTN_STATE                  mBtnState;
STATIC EFI_INPUT_KEY                     mQueue[KEY_QUEUE_CAP];
STATIC UINTN                             mHead;
STATIC UINTN                             mTail;
STATIC volatile BOOLEAN                  mStopped;

STATIC struct {
  EFI_KEY_DATA            Key;
  EFI_KEY_NOTIFY_FUNCTION Function;
} mNotifies[KEY_NOTIFY_CAP];

STATIC
BOOLEAN
FindSpmiV8Apid (
  IN  UINT16  Ppid,
  OUT UINT16  *OutApid
  )
{
  UINT32   Ver;
  UINT32   Feat;
  BOOLEAN  V8;
  BOOLEAN  Found;
  BOOLEAN  Ee0;
  UINT32   Count;

  Ver = MmioRead32 (BALDUR_SPMI_CORE + 0x00U);
  Feat = MmioRead32 (BALDUR_SPMI_CORE + 0x04U);
  if (Ver == 0U || Ver == 0xFFFFFFFFU) {
    return FALSE;
  }

  V8 = (((Ver >> 28) & 0xFU) >= 8U);
  Count = V8 ? (Feat & 0x1FFFU) : (Feat & 0x7FFU);
  if (Count == 0U || Count > BALDUR_SPMI_MAX_APIDS) {
    Count = 2048U;
  }
  mMaxApids = Count;

  Found = FALSE;
  (VOID)Ee0;
  for (UINT32 i = 0; i < Count; ++i) {
    UINT32 Map = MmioRead32 (BALDUR_SPMI_MAP + 4ULL * i);
    if (Map == 0U || Map == 0xFFFFFFFFU) {
      continue;
    }
    UINT32 EntryPpid = V8 ? (Map & 0xFFFU) : ((Map >> 8) & 0xFFFU);
    if (EntryPpid != Ppid) {
      continue;
    }
    *OutApid = (UINT16)i;
    Found = TRUE;
    break;
  }
  return Found;
}

STATIC
EFI_STATUS
SpmiObserverRead8 (
  IN  UINT16  Apid,
  IN  UINT8   Reg,
  OUT UINT8   *Value
  )
{
  if (Apid >= mMaxApids) {
    return EFI_INVALID_PARAMETER;
  }
  UINTN Channel = (UINTN)(BALDUR_SPMI_OBSERVER + SPMI_OBSV_STRIDE * Apid);
  MmioWrite32 (Channel + SPMI_OBSV_CMD, (SPMI_OP_EXT_READL << 27) | ((UINT32)Reg << 4));
  for (UINTN us = 0; us < SPMI_POLL_LIMIT_US; ++us) {
    UINT32 Status = MmioRead32 (Channel + SPMI_OBSV_STATUS);
    if ((Status & SPMI_STATUS_DONE) != 0U) {
      if ((Status & SPMI_STATUS_ERRORS) != 0U) {
        return EFI_DEVICE_ERROR;
      }
      *Value = (UINT8)(MmioRead32 (Channel + SPMI_OBSV_RDATA0) & 0xFFU);
      return EFI_SUCCESS;
    }
    gBS->Stall (1);
  }
  return EFI_TIMEOUT;
}

STATIC
UINT8
SampleHardwareKeys (
  VOID
  )
{
  UINT8   Keys = 0;
  UINT32  GpioIn;

  // Volume Up: SoC TLMM GPIO 101, active-low
  GpioIn = MmioRead32 (BALDUR_TLMM_BASE + BALDUR_VOL_UP_GPIO * 0x1000ULL + TLMM_GPIO_IN_OUT_OFF);
  if ((GpioIn & 1U) == 0U) {
    Keys |= BTN_VOL_UP;
  }

  // Power (bit 7) + Volume Down (bit 6): PMIC pon_hlos@1300 INT_RT_STS (active-high)
  if (mHasPon) {
    UINT8 Pon = 0;
    if (!EFI_ERROR (SpmiObserverRead8 (mPonApid, PMIC_REG_INT_RT_STS, &Pon))) {
      if ((Pon & PON_BIT_KPDPWR) != 0U) {
        Keys |= BTN_POWER;
      }
      if ((Pon & PON_BIT_RESIN) != 0U) {
        Keys |= BTN_VOL_DOWN;
      }
    }
  }

  return Keys;
}

STATIC
VOID
ButtonsStateInit (
  IN OUT BALDUR_BTN_STATE  *St,
  IN     UINT8             InitialKeys
  )
{
  St->Stable      = InitialKeys;
  St->Candidate   = InitialKeys;
  St->Samples     = BTN_DEBOUNCE_SAMPLES;
  St->PowerArmed  = 0;
  St->EscapeChord = ((InitialKeys & BTN_VOL_BOTH) == BTN_VOL_BOTH) ? 1U : 0U;
  St->PowerTicks  = 0;
}

STATIC
BALDUR_BTN_EVENT
ButtonsStateStep (
  IN OUT BALDUR_BTN_STATE  *St,
  IN     UINT8             SampledKeys
  )
{
  if ((St->Stable & BTN_POWER) != 0U && St->PowerArmed != 0U) {
    ++St->PowerTicks;
  }

  if (SampledKeys != St->Candidate) {
    St->Candidate = SampledKeys;
    St->Samples   = 1U;
    return BTN_EVENT_NONE;
  }

  if (St->Samples < BTN_DEBOUNCE_SAMPLES) {
    ++St->Samples;
  }
  if (St->Samples < BTN_DEBOUNCE_SAMPLES || SampledKeys == St->Stable) {
    return BTN_EVENT_NONE;
  }

  UINT8 Pressed  = (UINT8)(SampledKeys & ~St->Stable);
  UINT8 Released = (UINT8)(St->Stable & ~SampledKeys);
  St->Stable     = SampledKeys;

  BALDUR_BTN_EVENT Ev = BTN_EVENT_NONE;

  if ((SampledKeys & BTN_VOL_BOTH) == BTN_VOL_BOTH) {
    if (St->EscapeChord == 0U) {
      Ev = BTN_EVENT_ESC;
    }
    St->EscapeChord = 1U;
    St->PowerArmed  = 0U;
    return Ev;
  }

  if (St->EscapeChord != 0U) {
    if ((SampledKeys & BTN_VOL_BOTH) == 0U) {
      St->EscapeChord = 0U;
    }
    return BTN_EVENT_NONE;
  }

  if ((Pressed & BTN_VOL_UP) != 0U) {
    Ev = BTN_EVENT_UP;
  } else if ((Pressed & BTN_VOL_DOWN) != 0U) {
    Ev = BTN_EVENT_DOWN;
  }

  if ((Pressed & BTN_POWER) != 0U) {
    St->PowerArmed = 1U;
    St->PowerTicks = 0U;
  }

  if ((Released & BTN_POWER) != 0U) {
    if (St->PowerArmed != 0U && St->PowerTicks < BTN_POWER_HOLD_TICKS && Ev == BTN_EVENT_NONE) {
      Ev = BTN_EVENT_ENTER;
    }
    St->PowerArmed = 0U;
    St->PowerTicks = 0U;
  }

  return Ev;
}

STATIC
VOID
PushKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  UINTN Next = (mTail + 1U) % KEY_QUEUE_CAP;
  if (Next == mHead) {
    return;
  }
  mQueue[mTail].ScanCode    = ScanCode;
  mQueue[mTail].UnicodeChar = UnicodeChar;
  mTail                     = Next;
  gBS->SignalEvent (mInput.WaitForKey);

  EFI_KEY_DATA Data;
  ZeroMem (&Data, sizeof (Data));
  Data.Key.ScanCode    = ScanCode;
  Data.Key.UnicodeChar = UnicodeChar;
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
    if (mNotifies[i].Function != NULL &&
        mNotifies[i].Key.Key.ScanCode == ScanCode &&
        mNotifies[i].Key.Key.UnicodeChar == UnicodeChar)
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
  UINT8 Keys = SampleHardwareKeys ();
  BALDUR_BTN_EVENT Ev = ButtonsStateStep (&mBtnState, Keys);
  switch (Ev) {
    case BTN_EVENT_UP:
      PushKey (SCAN_UP, 0);
      break;
    case BTN_EVENT_DOWN:
      PushKey (SCAN_DOWN, 0);
      break;
    case BTN_EVENT_ENTER:
      PushKey (0, CHAR_CARRIAGE_RETURN);
      break;
    case BTN_EVENT_ESC:
      PushKey (SCAN_ESC, 0);
      break;
    default:
      break;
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
  if (!mStopped && mHead != mTail) {
    gBS->SignalEvent (Event);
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
  return mStopped ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  if (This != &mInput || Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  EFI_STATUS Status = mStopped ? EFI_DEVICE_ERROR : EFI_NOT_READY;
  if (mHead != mTail) {
    *Key   = mQueue[mHead];
    mHead  = (mHead + 1U) % KEY_QUEUE_CAP;
    Status = EFI_SUCCESS;
  }
  gBS->RestoreTPL (OldTpl);
  return Status;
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
  if (This != &mInputEx || KeyData == NULL) {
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
  if (This != &mInputEx || KeyToggleState == NULL) {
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
  if (This != &mInputEx || KeyData == NULL || KeyNotificationFunction == NULL || NotifyHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *NotifyHandle = NULL;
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
  if (This != &mInputEx || NotificationHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  EFI_STATUS Status = EFI_INVALID_PARAMETER;
  for (UINTN i = 0; i < KEY_NOTIFY_CAP; ++i) {
    if (&mNotifies[i] == NotificationHandle && mNotifies[i].Function != NULL) {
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
BaldurButtonsEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  (VOID)ImageHandle;

  mHasPon = FindSpmiV8Apid (BALDUR_PON_PPID, &mPonApid);

  ButtonsStateInit (&mBtnState, SampleHardwareKeys ());

  mInput.Reset                 = ButtonsReset;
  mInput.ReadKeyStroke         = ButtonsReadKeyStroke;
  mInputEx.Reset               = ButtonsResetEx;
  mInputEx.ReadKeyStrokeEx     = ButtonsReadKeyStrokeEx;
  mInputEx.SetState            = ButtonsSetState;
  mInputEx.RegisterKeyNotify   = ButtonsRegisterKeyNotify;
  mInputEx.UnregisterKeyNotify = ButtonsUnregisterKeyNotify;

  EFI_STATUS Status = gBS->CreateEvent (EVT_NOTIFY_WAIT, TPL_NOTIFY, WaitForKeyCallback, NULL, &mInput.WaitForKey);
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

  return EFI_SUCCESS;
}
