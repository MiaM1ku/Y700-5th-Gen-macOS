/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared Fastboot reboot-reason and bounded terminal state helpers for
 * UniXNULaunchDxe and UniXNULib (BaldurBootBridge.c).
 *
 * Requires Checkpoint.h, BaldurBootBoard.h, BootHandoff.h, BaldurSdam.h, and
 * UefiRuntimeServicesTableLib.h to be included beforehand.
 */
#ifndef BALDUR_BOOT_TERMINAL_H
#define BALDUR_BOOT_TERMINAL_H

static inline VOID
BaldurTerminalCheckpoint(struct mailbox *Box, CONST CHAR8 *Tag, CONST CHAR8 *Message)
{
    if (Box != NULL && Box->base != 0) {
        checkpoint(Box, Tag);
        checkpoint(Box, " ");
        checkpoint(Box, Message);
        checkpoint(Box, "\n");
    }
}

static inline EFI_STATUS
BaldurWriteFastbootRebootReason(struct mailbox *Box, CONST CHAR8 *Tag)
{
    // The reboot-reason cell Linux nvmem-reboot-mode writes for `reboot bootloader`.
    if (BALDUR_REBOOT_REASON_PPID == 0) {
        BaldurTerminalCheckpoint(Box, Tag, "fastboot unavailable: no reboot-reason cell");
        return EFI_UNSUPPORTED;
    }
    UINT16     Apid   = 0;
    UINT8      Old    = 0;
    EFI_STATUS Status = BaldurSdamFindEe0Apid(BALDUR_REBOOT_REASON_PPID, &Apid);
    if (!EFI_ERROR(Status)) {
        Status = BaldurSdamRead8(Apid, BALDUR_REBOOT_REASON_OFFSET, &Old);
    }
    if (!EFI_ERROR(Status)) {
        UINT8 Keep = (UINT8)((1U << BALDUR_REBOOT_REASON_SHIFT) - 1U);
        UINT8 Next = (UINT8)((Old & Keep) | (BALDUR_REBOOT_MODE_BOOTLOADER << BALDUR_REBOOT_REASON_SHIFT));
        Status = BaldurSdamWriteVerified8(Apid, BALDUR_REBOOT_REASON_OFFSET, Next);
    }
    if (EFI_ERROR(Status)) {
        BaldurTerminalCheckpoint(Box, Tag, "fastboot failed: reboot-reason write");
        return Status;
    }
    struct stage0_sdam_io Sdam;
    UINT16                SdamApid = 0;
    if (!EFI_ERROR(BaldurSdamInit(&Sdam, &SdamApid))) {
        (VOID)stage0_sdam_guard_clear(&Sdam);
    }
    BaldurTerminalCheckpoint(Box, Tag, "fastboot reason written");
    return EFI_SUCCESS;
}

static inline EFI_STATUS
BaldurEnterFastboot(struct mailbox *Box, CONST CHAR8 *Tag)
{
    EFI_STATUS Status = BaldurWriteFastbootRebootReason(Box, Tag);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}

static inline enum boot_vbus_state
BaldurProbeVbusState(VOID)
{
    /*
     * On SM8750/PMIH0108, Linux exposes no HLOS SPMI USBIN/VBUS status
     * peripheral (arch/arm64/boot/dts/qcom/pmih0108.dtsi only has temp-alarm,
     * gpios, and eusb2-repeater; USB VBUS telemetry lives on ADSP charger_pd
     * via drivers/power/supply/qcom_battmgr.c). Without a documented SPMI
     * observer register, return UNKNOWN so terminal recovery enters Fastboot.
     */
#if defined(BALDUR_VBUS_PPID) && (BALDUR_VBUS_PPID != 0)
    UINT16 Apid = 0;
    UINT8  Val  = 0;
    if (EFI_ERROR(BaldurSdamFindEe0Apid(BALDUR_VBUS_PPID, &Apid)) ||
        EFI_ERROR(BaldurSdamRead8(Apid, BALDUR_VBUS_OFFSET, &Val))) {
        return BOOT_VBUS_UNKNOWN;
    }
    return ((Val & BALDUR_VBUS_MASK) != 0U) ? BOOT_VBUS_PRESENT : BOOT_VBUS_ABSENT;
#else
    return BOOT_VBUS_UNKNOWN;
#endif
}

static inline VOID
BaldurEnterTerminalState(struct mailbox *Box, CONST CHAR8 *Tag)
{
    enum boot_terminal_action Action = boot_terminal_action_for(BaldurProbeVbusState());
    if (Action == BOOT_TERMINAL_SHUTDOWN) {
        BaldurTerminalCheckpoint(Box, Tag, "terminal shutdown (no VBUS)");
        gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
        return;
    }
    (VOID)BaldurEnterFastboot(Box, Tag);
    BaldurTerminalCheckpoint(Box, Tag, "terminal fastboot failed; shutting down");
    gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
}

#endif /* BALDUR_BOOT_TERMINAL_H */
