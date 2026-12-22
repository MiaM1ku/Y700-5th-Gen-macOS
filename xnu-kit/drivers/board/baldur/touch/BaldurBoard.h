// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850) Novatek NT36536 SPI19 touch.
// Verified from baldur-live-fdt.dtb & baldur-touch.dtsi: pinctrl@f000000, SPI19 gpio48..51, irq 158, reset 66.
#pragma once
#include <stdint.h>
namespace baldur {
constexpr uint32_t tlmm = 0x0f100000, stride = 0x1000;
constexpr unsigned miso = 48, mosi = 49, clk = 50, cs = 51, irq = 158;
constexpr unsigned panelReset = 66, spiMaxHz = 12000000;
constexpr int width = 1904, height = 3040;
constexpr char firmwarePath[] = "/Library/Firmware/novatek/novatek_ts_fw.bin";
constexpr unsigned imageSize = 253952;
constexpr uint8_t digest[] = {
    0xa3,0x74,0xce,0x08,0x56,0xf9,0xe6,0x1b,0xd6,0x2d,0xe9,0x55,0xe9,0x3d,0x25,0x85,
    0x96,0x3a,0x06,0x36,0xff,0x73,0x90,0xde,0x22,0x48,0x38,0x6e,0x89,0x6c,0x11,0x4f
};
}
