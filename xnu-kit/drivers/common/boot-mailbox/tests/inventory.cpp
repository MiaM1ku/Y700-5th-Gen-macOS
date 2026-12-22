// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for BaldurBootMailbox installed-OS decoding, property
// derivation (have-android, have-linux) and request-next gating.
#include <assert.h>
#include <stdint.h>

#include "../BootInventory.h"

int main(void)
{
    uint32_t mask = 0xFFFFFFFFu;

    /* Invalid lengths and null pointers decode to 0 and return false. */
    assert(!baldur_boot_decode_installed_os(nullptr, 4, &mask) && mask == 0u);
    const uint8_t short_buf[3] = { 0x0e, 0, 0 };
    assert(!baldur_boot_decode_installed_os(short_buf, 3, &mask) && mask == 0u);
    const uint8_t long_buf[8] = { 0x0e, 0, 0, 0, 0, 0, 0, 0 };
    assert(!baldur_boot_decode_installed_os(long_buf, 8, &mask) && mask == 0u);

    /* Little-endian u32 decoding strips unknown bits outside STAGE0_OS_ALL_MASK. */
    const uint8_t all_plus_junk[4] = { 0xFFu, 0x12u, 0x34u, 0x56u };
    assert(baldur_boot_decode_installed_os(all_plus_junk, 4, &mask));
    assert(mask == STAGE0_OS_ALL_MASK);
    assert(baldur_boot_have_android(mask));
    assert(baldur_boot_have_linux(mask));

    /* macOS + Android only (03:43 case: linux_rootfs empty): have-linux is false,
     * have-android is true, request-next rejects linux and accepts android/macos/menu. */
    const uint8_t mac_and[4] = { static_cast<uint8_t>(STAGE0_OS_MACOS | STAGE0_OS_ANDROID), 0, 0, 0 };
    assert(baldur_boot_decode_installed_os(mac_and, 4, &mask));
    assert(mask == (STAGE0_OS_MACOS | STAGE0_OS_ANDROID));
    assert(baldur_boot_have_android(mask));
    assert(!baldur_boot_have_linux(mask));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_MENU));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_NONE));

    /* macOS + Linux only (temp boot / no Android): have-android false, have-linux true. */
    const uint8_t mac_lnx[4] = { static_cast<uint8_t>(STAGE0_OS_MACOS | STAGE0_OS_LINUX), 0, 0, 0 };
    assert(baldur_boot_decode_installed_os(mac_lnx, 4, &mask));
    assert(!baldur_boot_have_android(mask));
    assert(baldur_boot_have_linux(mask));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_MENU));

    /* Empty inventory: no OS target allowed, menu still allowed. */
    const uint8_t empty[4] = { 0, 0, 0, 0 };
    assert(baldur_boot_decode_installed_os(empty, 4, &mask) && mask == 0u);
    assert(!baldur_boot_have_android(mask) && !baldur_boot_have_linux(mask));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_MACOS));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_LINUX));
    assert(!baldur_boot_request_allowed(mask, STAGE0_ID_ANDROID));
    assert(baldur_boot_request_allowed(mask, STAGE0_ID_MENU));

    return 0;
}
