/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Shared PMIC SPMI arbiter v7 EE 0 SDAM2 read/write helpers for UEFI modules
 * (UniXNULib, UniXNULaunchDxe, DarwinLoader).
 * Hardware reference: Linux drivers/spmi/spmi-pmic-arb.c (v7).
 */
#ifndef BALDUR_SDAM_H
#define BALDUR_SDAM_H

#define BALDUR_SPMI_APID_MAP_OFFSET  0x2000U
#define BALDUR_SPMI_MAX_APIDS        1024U
#define BALDUR_SPMI_OBSV_STRIDE      0x20U
#define BALDUR_SPMI_CHNL_STRIDE      0x1000U
#define BALDUR_SPMI_REG_CMD          0x00U
#define BALDUR_SPMI_REG_STATUS       0x08U
#define BALDUR_SPMI_REG_WDATA0       0x10U
#define BALDUR_SPMI_REG_RDATA0       0x18U
#define BALDUR_SPMI_OP_EXT_WRITEL    0U
#define BALDUR_SPMI_OP_EXT_READL     1U
#define BALDUR_SPMI_STATUS_DONE      0x01U
#define BALDUR_SPMI_STATUS_ERRORS    0x0EU

/* Linux drivers/spmi/spmi-pmic-arb.c pmic_arb_wait_for_done (1000 us ceiling). */
#define BALDUR_SPMI_POLL_LIMIT_US    1000U

STATIC EFI_STATUS
BaldurSpmiWaitChannel(UINTN ChannelBase)
{
    for (UINTN us = 0; us < BALDUR_SPMI_POLL_LIMIT_US; ++us) {
        UINT32 Status = MmioRead32(ChannelBase + BALDUR_SPMI_REG_STATUS);
        if ((Status & BALDUR_SPMI_STATUS_DONE) != 0) {
            return (Status & BALDUR_SPMI_STATUS_ERRORS) != 0 ? EFI_DEVICE_ERROR : EFI_SUCCESS;
        }
        gBS->Stall(1);
    }
    return EFI_TIMEOUT;
}

STATIC EFI_STATUS
BaldurSdamFindEe0Apid(UINT16 Ppid, UINT16 *OutApid)
{
    if (Ppid == 0 || OutApid == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    UINT32 Version = MmioRead32(BALDUR_SPMI_CORE);
    UINT32 Count   = MmioRead32(BALDUR_SPMI_CORE + 4U) & 0x7FFU;
    if ((Version >> 28) != 7U || Count == 0 || Count > BALDUR_SPMI_MAX_APIDS) {
        return EFI_UNSUPPORTED;
    }
    for (UINT32 i = 0; i < Count; ++i) {
        UINT32 Map = MmioRead32(BALDUR_SPMI_CORE + BALDUR_SPMI_APID_MAP_OFFSET + 4U * i);
        if (Map == 0 || ((Map >> 8) & 0xFFFU) != Ppid) {
            continue;
        }
        if ((MmioRead32(BALDUR_SPMI_CONFIG + 4U * i) & 0x7U) == 0) {
            *OutApid = (UINT16)i;
            return EFI_SUCCESS;
        }
    }
    return EFI_NOT_FOUND;
}

STATIC EFI_STATUS
BaldurSdamRead8(UINT16 Apid, UINT8 Offset, UINT8 *Value)
{
    UINTN Obsv = BALDUR_SPMI_OBSERVER + (UINTN)BALDUR_SPMI_OBSV_STRIDE * Apid;
    MmioWrite32(Obsv + BALDUR_SPMI_REG_CMD, (BALDUR_SPMI_OP_EXT_READL << 27) | ((UINT32)Offset << 4));
    EFI_STATUS Status = BaldurSpmiWaitChannel(Obsv);
    if (!EFI_ERROR(Status)) {
        *Value = (UINT8)MmioRead32(Obsv + BALDUR_SPMI_REG_RDATA0);
    }
    return Status;
}

STATIC EFI_STATUS
BaldurSdamWriteVerified8(UINT16 Apid, UINT8 Offset, UINT8 Value)
{
    UINTN Chnl = BALDUR_SPMI_CHANNELS + (UINTN)BALDUR_SPMI_CHNL_STRIDE * Apid;
    MmioWrite32(Chnl + BALDUR_SPMI_REG_WDATA0, Value);
    MmioWrite32(Chnl + BALDUR_SPMI_REG_CMD, (BALDUR_SPMI_OP_EXT_WRITEL << 27) | ((UINT32)Offset << 4));
    EFI_STATUS Status = BaldurSpmiWaitChannel(Chnl);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    UINT8 ReadBack = (UINT8)~Value;
    Status = BaldurSdamRead8(Apid, Offset, &ReadBack);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    return ReadBack == Value ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

STATIC int
BaldurSdamIoRead8(VOID *Ctx, stage0_u8 Reg, stage0_u8 *Val)
{
    UINT16 Apid = *(CONST UINT16 *)Ctx;
    UINT8  V    = 0;
    if (EFI_ERROR(BaldurSdamRead8(Apid, (UINT8)Reg, &V))) {
        return -1;
    }
    *Val = (stage0_u8)V;
    return 0;
}

STATIC int
BaldurSdamIoWrite8(VOID *Ctx, stage0_u8 Reg, stage0_u8 Val)
{
    UINT16 Apid = *(CONST UINT16 *)Ctx;
    return EFI_ERROR(BaldurSdamWriteVerified8(Apid, (UINT8)Reg, (UINT8)Val)) ? -1 : 0;
}

STATIC EFI_STATUS
BaldurSdamInit(struct stage0_sdam_io *Io, UINT16 *ApidSlot)
{
    if (Io == NULL || ApidSlot == NULL || BALDUR_SDAM_PPID == 0 ||
        BALDUR_SDAM_OFFSET < STAGE0_SDAM_MIN_OFFSET ||
        (UINTN)BALDUR_SDAM_OFFSET + STAGE0_SDAM_BYTES > STAGE0_SDAM_MAX_END) {
        return EFI_UNSUPPORTED;
    }
    EFI_STATUS Status = BaldurSdamFindEe0Apid(BALDUR_SDAM_PPID, ApidSlot);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    Io->read8  = BaldurSdamIoRead8;
    Io->write8 = BaldurSdamIoWrite8;
    Io->ctx    = ApidSlot;
    Io->base   = (stage0_u8)BALDUR_SDAM_OFFSET;
    return EFI_SUCCESS;
}

#endif /* BALDUR_SDAM_H */
