// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal UTF8StrToUCS2 implementation for upstream Ext4Dxe (Mu_Basecore omits RedfishPkg).
#include <Library/BaseUcs2Utf8Lib.h>
#include <Library/MemoryAllocationLib.h>

EFI_STATUS
EFIAPI
UTF8StrToUCS2 (
  IN  CHAR8   *Utf8StrPtr,
  OUT CHAR16  **Ucs2StrPtr
  )
{
    if (Utf8StrPtr == NULL || Ucs2StrPtr == NULL) return EFI_INVALID_PARAMETER;

    CONST UINT8 *src = (CONST UINT8 *)Utf8StrPtr;
    UINTN len = 0;
    while (src[len] != 0) ++len;

    CHAR16 *out = AllocatePool((len + 1) * sizeof(CHAR16));
    if (out == NULL) return EFI_OUT_OF_RESOURCES;

    UINTN o = 0;
    for (UINTN i = 0; i < len;) {
        UINT32 cp;
        UINT8 b0 = src[i];
        if (b0 < 0x80U) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0U) == 0xC0U) {
            if (i + 1 >= len || (src[i + 1] & 0xC0U) != 0x80U) goto Bad;
            cp = ((UINT32)(b0 & 0x1FU) << 6) | (src[i + 1] & 0x3FU);
            if (cp < 0x80U) goto Bad;
            i += 2;
        } else if ((b0 & 0xF0U) == 0xE0U) {
            if (i + 2 >= len || (src[i + 1] & 0xC0U) != 0x80U || (src[i + 2] & 0xC0U) != 0x80U) goto Bad;
            cp = ((UINT32)(b0 & 0x0FU) << 12) | ((UINT32)(src[i + 1] & 0x3FU) << 6) | (src[i + 2] & 0x3FU);
            if (cp < 0x800U || (cp >= 0xD800U && cp <= 0xDFFFU)) goto Bad;
            i += 3;
        } else {
            goto Bad;
        }
        out[o++] = (CHAR16)cp;
    }
    out[o] = L'\0';
    *Ucs2StrPtr = out;
    return EFI_SUCCESS;

Bad:
    FreePool(out);
    return EFI_INVALID_PARAMETER;
}
