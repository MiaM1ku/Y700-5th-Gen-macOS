// SPDX-License-Identifier: BSD-2-Clause-Patent
// FSA4480 Type-C SBU/USB2 switch model for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur, SM8850).
// Hardware facts: live-fdt.dtb (/soc/qcom,qupv3_1_geni_se@ac0000/i2c@a94000/fsa4480_i2c@43, GPIO 52 SDA / 53 SCL)
// and ON Semiconductor FSA4480 datasheet / mainline fsa4480 specification (including USB 2.0 retention in DP Pin C/E).
#pragma once
#include <stdint.h>
#include "DpHw.h"
#include "DpPort.h"

namespace sm8750dp::baldur {

// FSA4480 8-bit register map.
constexpr uint8_t kFsaRegDeviceId = 0x00;
constexpr uint8_t kFsaRegSwitchEnable = 0x04;
constexpr uint8_t kFsaRegSwitchSelect = 0x05;
constexpr uint8_t kFsaRegSwitchStatus1 = 0x07;
constexpr uint8_t kFsaRegFuncEnable = 0x12;
constexpr uint8_t kFsaRegReset = 0x1e;

// SWITCH_ENABLE (0x04) bits.
constexpr uint8_t kFsaEnDevice = 0x80;
constexpr uint8_t kFsaEnSbu = 0x60;   // bits 6:5 (SBU1/SBU2 switches)
constexpr uint8_t kFsaEnUsb = 0x18;   // bits 4:3 (USB 2.0 DN/DP switches)

// SWITCH_SELECT (0x05) bits. Normal SBU orientation has bits 6:5 clear; reverse sets bits 6:5.
constexpr uint8_t kFsaSelSbuReverse = 0x60;
constexpr uint8_t kFsaSelUsb = 0x18;

// Break-before-make settle times required by the FSA4480 SBU analog switch.
constexpr unsigned kFsaSbuOffDelayUs = 35;
constexpr unsigned kFsaSbuOnDelayUs = 15;

struct Fsa4480Plan {
  bool valid = false;
  uint8_t enable = uint8_t(kFsaEnDevice | kFsaEnUsb);
  uint8_t select = kFsaSelUsb;
  bool sbuEnabled = false;
  bool reverse = false;
  bool usb2Enabled = true;
};

struct Fsa4480Snapshot {
  bool ok = false;
  uint8_t deviceId = 0;
  uint8_t enable = 0;
  uint8_t select = 0;
  uint8_t status1 = 0;
};

// Plan FSA4480 register values for baldur's bottom Type-C port (connector 0, I2C5 @ 0x43).
// Unlike WCD9390-USBSS, FSA4480 ALWAYS keeps USB 2.0 DN/DP enabled across all DP pin assignments
// (C, D, E, F) so USB-C HDMI/DP hubs and HID peripherals stay functional alongside 4-lane DP.
constexpr Fsa4480Plan fsa4480Plan(bool dpMode, uint8_t pin, uint8_t orientation, bool swapSbu = false)
{
  Fsa4480Plan p{};
  if (!dpMode) {
    p.valid = true;
    p.enable = uint8_t(kFsaEnDevice | kFsaEnUsb);
    p.select = kFsaSelUsb;
    p.sbuEnabled = false;
    p.reverse = false;
    p.usb2Enabled = true;
    return p;
  }
  const PinInfo info = pinInfo(pin);
  if (!info.supported || orientation > 1) return p;

  const bool rev = (orientation == 1) ^ swapSbu;
  p.valid = true;
  p.enable = uint8_t(kFsaEnDevice | kFsaEnUsb | kFsaEnSbu);
  p.select = uint8_t(kFsaSelUsb | (rev ? kFsaSelSbuReverse : 0u));
  p.sbuEnabled = true;
  p.reverse = rev;
  p.usb2Enabled = true;
  return p;
}

// Read-only FSA4480 register census (zero writes; safe in Level 1 survey).
template <typename Bus>
bool fsa4480Probe(Bus &bus, Fsa4480Snapshot &out)
{
  out = {};
  uint8_t id = 0, en = 0, sel = 0, st = 0;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegDeviceId, id)) return false;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegSwitchEnable, en)) return false;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegSwitchSelect, sel)) return false;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegSwitchStatus1, st)) return false;
  out.ok = true;
  out.deviceId = id;
  out.enable = en;
  out.select = sel;
  out.status1 = st;
  return true;
}

// Apply a validated FSA4480 switch configuration with break-before-make SBU timing and readback check.
template <typename Bus>
bool fsa4480Apply(Bus &bus, const Fsa4480Plan &plan, Fsa4480Snapshot &after)
{
  after = {};
  if (!plan.valid) return false;

  uint8_t curEnable = 0, curSelect = 0;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegSwitchEnable, curEnable)) return false;
  if (!bus.i2cReadReg(kFsa4480Addr, kFsaRegSwitchSelect, curSelect)) return false;

  const uint8_t managedEnableMask = uint8_t(kFsaEnDevice | kFsaEnSbu | kFsaEnUsb);
  const uint8_t managedSelectMask = uint8_t(kFsaSelSbuReverse | kFsaSelUsb);
  const bool alreadySet = (curEnable & managedEnableMask) == plan.enable &&
                          (curSelect & managedSelectMask) == plan.select;
  if (!alreadySet) {
    // Turn SBU switches off first when changing SBU routing to prevent transient shorting.
    if (curEnable & kFsaEnSbu) {
      const uint8_t sbuOff = uint8_t(curEnable & ~kFsaEnSbu);
      if (!bus.i2cWriteReg(kFsa4480Addr, kFsaRegSwitchEnable, sbuOff)) return false;
      bus.delayUs(kFsaSbuOffDelayUs);
    }
    if (!bus.i2cWriteReg(kFsa4480Addr, kFsaRegSwitchSelect, plan.select)) return false;
    if (!bus.i2cWriteReg(kFsa4480Addr, kFsaRegSwitchEnable, plan.enable)) return false;
    if (plan.sbuEnabled) bus.delayUs(kFsaSbuOnDelayUs);
  }

  if (!fsa4480Probe(bus, after)) return false;
  return (after.enable & managedEnableMask) == plan.enable &&
         (after.select & managedSelectMask) == plan.select;
}

}  // namespace sm8750dp::baldur
