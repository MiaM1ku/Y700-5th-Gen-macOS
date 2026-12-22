/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <Base.h>
#include <Uefi.h>

EFI_STATUS
EFIAPI
UTF8StrToUCS2 (
  IN  CHAR8   *Utf8StrPtr,
  OUT CHAR16  **Ucs2StrPtr
  );
