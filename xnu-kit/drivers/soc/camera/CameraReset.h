// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hardware reference: Linux pinctrl-spmi-gpio.c at 658c139dd9f3f51acd019545febb65f7a7956be2.
#pragma once
#include <stdint.h>
namespace baldurcamera {
// LV/MV GPIO: normal digital output, VIN1, no pull, medium CMOS drive.
// Read back every byte; the caller supplies the one board-selected APID.
template<class Read, class Write>
bool pmicReset(bool high, Read read, Write write) {
    const uint8_t regs[] = {0x46,0x44,0x40,0x41,0x42,0x45,0x46};
    const uint8_t values[] = {0, uint8_t(high ? 0x80 : 0), 1, 1, 5, 2, 0x80};
    for (unsigned i=0; i<sizeof regs; ++i) {
        uint8_t got=0;
        if (!write(regs[i],values[i]) || !read(regs[i],got) || got!=values[i]) return false;
    }
    return true;
}
}
