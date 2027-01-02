// SPDX-License-Identifier: MIT
// Portable YCbCr IOSurface pixel-format range and color-matrix helpers for NativeMetal.
// Fixes two macOS VideoToolbox <-> NativeMetal interop bugs:
//   1. 10-bit full-range formats ('xf20', 'xf22', 'xf44') carry 'f' in byte 2 (0x78663230),
//      not byte 0; checking only (ostype & 0xff) == 'f' misclassified 10-bit full-range as video range.
//   2. Display P3 surfaces ('P3_D65', 'DCI_P3') use BT.709 YCbCr matrix coefficients rather than BT.601.
#pragma once
#include <stdint.h>
#include <string.h>

namespace nativemetal {

constexpr uint32_t makeOsType(char a, char b, char c, char d)
{
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}

constexpr bool isFullRangeYCbCrOsType(uint32_t ostype)
{
    if ((ostype & 0xffu) == 'f')
        return true; // '420f', '422f', '444f', 'y42f'
    return ostype == makeOsType('x', 'f', '2', '0') ||
           ostype == makeOsType('x', 'f', '2', '2') ||
           ostype == makeOsType('x', 'f', '4', '4') ||
           ostype == makeOsType('p', 'f', '2', '0');
}

inline void resolveYCbCrMatrixCoeffs(const char *matrix, double &kr, double &kb)
{
    // Default BT.601
    kr = 0.299;
    kb = 0.114;
    if (!matrix || !*matrix)
        return;
    if (strcmp(matrix, "ITU_R_709_2") == 0 ||
        strcmp(matrix, "SMPTE_240M_1995") == 0 ||
        strcmp(matrix, "P3_D65") == 0 ||
        strcmp(matrix, "DCI_P3") == 0) {
        kr = 0.2126;
        kb = 0.0722;
    } else if (strcmp(matrix, "ITU_R_2020") == 0) {
        kr = 0.2627;
        kb = 0.0593;
    }
}

} // namespace nativemetal
