// SPDX-License-Identifier: GPL-2.0-only
// Awinic AW88461 (PID 0x2308) speaker amplifier driver for SM8850 (TB-323FU / baldur):
//   - Power rail: L12B_E0 (1800 mV, shared with panel VDDIO)
//   - I2C bus: QUP1 SE4 on TLMM GPIO 36 (SDA) / GPIO 37 (SCL), bit-banged with burst pin restore
//   - Amps: Left (ch0) at 0x34 reset GPIO 114, Right (ch1) at 0x37 reset GPIO 71
//   - Runtime ACF profile loaded via XNU VFS from /Library/Firmware/BaldurAudio/aw882xx_acf.bin
//   - Primary MI2S RX pins: GPIO 122 (SCK), 125 (WS), 123 (SD0), 124 (SD1), func 1, 8 mA, bias-disable
// Register & startup sequences match tb323fu-linux aw882xx (PID 0x2308).
#include <IOKit/IOService.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include "Hardware.h"
#include "BaldurAudioBoard.h"
#include "AwRegisters.h"
#include "AwSysst.h"
#include "AwAcf.h"
#include "BitI2c.h"

extern "C" int baldur_adsp_vrm_enable(const char *resource, uint32_t millivolts);

namespace baldur {
namespace {
constexpr unsigned kRegId = 0x00u;
constexpr unsigned kRegSysst = 0x01u;
constexpr unsigned kRegSysint = 0x02u;
constexpr unsigned kRegSysintm = 0x03u;
constexpr unsigned kRegSysctrl = 0x04u;
constexpr unsigned kRegSysctrl2 = 0x05u;
constexpr unsigned kRegDbgctrl = 0x1fu;
constexpr uint16_t kSoftResetVal = 0x55aau;

// PID 0x2308 SYSCTRL (0x04) bits.
constexpr unsigned kBitPwdn = 1u << 0;
constexpr unsigned kBitAmppd = 1u << 1;
constexpr unsigned kBitHmute = 1u << 8;
constexpr unsigned kBitI2sTxEn = 1u << 13;
constexpr unsigned kBitUlsHmute = 1u << 15;
// PID 0x2308 DBGCTRL (0x1f) CCO_MUX bit 13 (0 = divided, 1 = bypass).
constexpr unsigned kBitCcoMux = 1u << 13;

struct Pin { Mmio reg; uint32_t ctl, io; };
struct Bus { Pin sda, scl; sm8750audio::BitI2c io; };

Bus gBus;
Pin gI2s[4];
Pin gReset[aw::kMaxAmps];
aw::AcfTable gAcf;
bool gBusMuxed;
bool gRailVoted;
bool gAcfLoaded;
const char *gAcfStatus = "not loaded";
unsigned gIdentified;
unsigned gAtten = BALDUR_AUDIO_DEFAULT_ATTEN;
uint32_t gAmpIds[aw::kMaxAmps];
uint32_t gLastSysst[aw::kMaxAmps];

bool foreign(uint32_t ctl) {
    return (ctl & (1u << 11)) && !(ctl & (1u << 12));
}
// Kaanapali TLMM I2C strong pull-up enable is bit 13 (tb323fu-linux patch 0044).
uint32_t i2cCtl(uint32_t found, bool low) {
    return (found & ~0x23fu) | 0x2003u | (low ? 0x200u : 0u);
}
void delayUs(void *, unsigned us) {
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(uint64_t(us) * 1000, &interval);
    const uint64_t start = mach_absolute_time();
    while (mach_absolute_time() - start < interval) asm volatile("yield");
}
bool mapPin(Pin &pin, unsigned number) {
    if (pin.reg.map) return true;
    if (!pin.reg.open(BALDUR_AUDIO_TLMM + number * 0x1000u, 4096)) return false;
    pin.ctl = pin.reg.read(0);
    pin.io = pin.reg.read(4);
    if (foreign(pin.ctl)) {
        IOLog("BaldurAudio: gpio%u is routed to island TLMM (ctl %#x), refusing\n", number, pin.ctl);
        pin.reg.close();
        return false;
    }
    return true;
}
void restore(Pin &pin) {
    if (!pin.reg.map) return;
    pin.reg.write(4, pin.io & 2u);
    pin.reg.write(0, pin.ctl);
    pin.reg.close();
}
void line(Pin &pin, bool high) {
    pin.reg.write(0, i2cCtl(pin.ctl, !high));
}
bool ensureBusMapped() {
    if (gBus.sda.reg.map && gBus.scl.reg.map) return true;
    if (!mapPin(gBus.sda, baldur_i2c_pins[0]) || !mapPin(gBus.scl, baldur_i2c_pins[1])) {
        restore(gBus.sda);
        restore(gBus.scl);
        return false;
    }
    gBus.io.configure({&gBus,
        [](void *p, bool h) { line(static_cast<Bus *>(p)->sda, h); },
        [](void *p, bool h) { line(static_cast<Bus *>(p)->scl, h); },
        [](void *p) { return bool(static_cast<Bus *>(p)->sda.reg.read(4) & 1u); },
        [](void *p) { return bool(static_cast<Bus *>(p)->scl.reg.read(4) & 1u); },
        delayUs}, 3, 2000);
    return true;
}
void ensureMuxed() {
    if (gBusMuxed) return;
    gBus.sda.reg.write(4, 0);
    gBus.scl.reg.write(4, 0);
    line(gBus.sda, true);
    line(gBus.scl, true);
    gBusMuxed = true;
    delayUs(nullptr, 12);
}
void finishBurst() {
    if (!gBusMuxed) return;
    gBus.sda.reg.write(4, gBus.sda.io & 2u);
    gBus.sda.reg.write(0, gBus.sda.ctl);
    gBus.scl.reg.write(4, gBus.scl.io & 2u);
    gBus.scl.reg.write(0, gBus.scl.ctl);
    gBusMuxed = false;
}
bool readReg(unsigned n, unsigned reg, unsigned &value) {
    if (n >= BALDUR_AUDIO_AMP_COUNT) return false;
    ensureMuxed();
    uint8_t cmd = uint8_t(reg), bytes[2] = {};
    if (gBus.io.writeRead(uint8_t(baldur_amp_addrs[n]), &cmd, 1, bytes, 2) != sm8750audio::I2c::ok) return false;
    value = (unsigned(bytes[0]) << 8) | bytes[1];
    return true;
}
bool writeReg(unsigned n, unsigned reg, unsigned value) {
    if (n >= BALDUR_AUDIO_AMP_COUNT) return false;
    ensureMuxed();
    uint8_t bytes[3] = {uint8_t(reg), uint8_t(value >> 8), uint8_t(value)};
    return gBus.io.write(uint8_t(baldur_amp_addrs[n]), bytes, 3) == sm8750audio::I2c::ok;
}
bool updateReg(unsigned n, unsigned reg, unsigned keep, unsigned value) {
    unsigned cur = 0;
    return readReg(n, reg, cur) && writeReg(n, reg, (cur & keep) | value);
}

bool ensureAmpSupply() {
    if (gRailVoted) return true;
    const int rc = baldur_adsp_vrm_enable(BALDUR_AUDIO_AMP_SUPPLY, BALDUR_AUDIO_AMP_SUPPLY_MV);
    if (rc) {
        IOLog("BaldurAudio: %s (%u mV) VRM vote failed rc=%d\n",
              BALDUR_AUDIO_AMP_SUPPLY, BALDUR_AUDIO_AMP_SUPPLY_MV, rc);
        return false;
    }
    gRailVoted = true;
    return true;
}

bool loadAcfFile() {
    if (gAcfLoaded) return true;
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int err = vnode_open(BALDUR_AUDIO_ACF_PATH, FREAD, 0, VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
    if (err) {
        gAcfStatus = "open failed";
        IOLog("BaldurAudio: ACF open %s failed err=%d\n", BALDUR_AUDIO_ACF_PATH, err);
        return false;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    uint64_t size = 0;
    if (!vnode_isreg(vp) || vnode_getattr(vp, &va, ctx) || !VATTR_IS_SUPPORTED(&va, va_data_size)) {
        vnode_close(vp, FREAD, ctx);
        gAcfStatus = "not a regular file";
        return false;
    }
    size = va.va_data_size;
    if (size < 80u || size > aw::kAcfMaxBytes) {
        vnode_close(vp, FREAD, ctx);
        gAcfStatus = "file size out of range";
        IOLog("BaldurAudio: ACF size %llu invalid\n", (unsigned long long)size);
        return false;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(vm_size_t(size)));
    if (!buf) {
        vnode_close(vp, FREAD, ctx);
        gAcfStatus = "out of memory";
        return false;
    }
    int resid = int(size);
    err = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf), int(size), 0, UIO_SYSSPACE, IO_NOAUTH,
                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_close(vp, FREAD, ctx);
    if (err || resid != 0) {
        IOFreeData(buf, vm_size_t(size));
        gAcfStatus = "read failed";
        IOLog("BaldurAudio: ACF read failed err=%d resid=%d\n", err, resid);
        return false;
    }
    const char *parseErr = nullptr;
    const bool ok = aw::parseAcf(buf, uint32_t(size), gAcf, &parseErr);
    IOFreeData(buf, vm_size_t(size));
    if (!ok) {
        gAcfStatus = parseErr ? parseErr : "parse failed";
        IOLog("BaldurAudio: ACF parse failed: %s\n", gAcfStatus);
        return false;
    }
    gAcfLoaded = true;
    gAcfStatus = "ok";
    IOLog("BaldurAudio: ACF loaded (%llu B, ver %#x, regs %u/%u, initVol %u/%u, atten %u)\n",
          (unsigned long long)size, gAcf.headerVersion, gAcf.amp[0].count, gAcf.amp[1].count,
          gAcf.amp[0].initVolume, gAcf.amp[1].initVolume, gAtten);
    return true;
}

bool pulseResets() {
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        if (!mapPin(gReset[n], baldur_amp_reset_pins[n])) return false;
    }
    // Active-low hardware RSTN: drive LOW 2 ms, then HIGH 3 ms (aw882xx_hw_reset).
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        const uint32_t outCtl = (gReset[n].ctl & ~0x3ffu) | (1u << 9);
        gReset[n].reg.write(4, 0u);
        gReset[n].reg.write(0, outCtl);
    }
    IOSleep(2);
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        gReset[n].reg.write(4, 2u);
    }
    IOSleep(3);
    return true;
}

bool preset(unsigned n) {
    const auto &prof = gAcf.amp[n];
    for (unsigned i = 0; i < prof.count; ++i) {
        const unsigned reg = prof.regs[i].reg;
        unsigned value = prof.regs[i].value;
        if (reg <= kRegSysint) continue; // Read-only ID/SYSST/SYSINT
        if (reg == kRegSysintm) {
            value = 0xffffu;
        } else if (reg == kRegSysctrl) {
            // Keep powered down, muted, and TX feedback disabled until start.
            value = (value & ~kBitI2sTxEn) | kBitUlsHmute | kBitHmute | kBitAmppd | kBitPwdn;
        } else if (reg == kRegSysctrl2) {
            const uint16_t vol = aw::attenuatedVolume(uint16_t(value & 0x3ffu), gAtten);
            value = (value & ~0x3ffu) | vol;
        }
        if (!writeReg(n, reg, value)) return false;
    }
    return true;
}

bool pllWait(unsigned n) {
    unsigned value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        if (!readReg(n, kRegSysst, value)) return false;
        gLastSysst[n] = value;
        if (aw88261_sysst_ready(value)) return true;
        IOSleep(2);
    }
    return false;
}

// PID 0x2308 PLL check: mode 1 (PLLS|CLKS), with mode 2 CCO_MUX fallback (DBGCTRL bit 13).
bool pllCheck(unsigned n) {
    if (pllWait(n)) return true;
    unsigned dbg = 0;
    if (!readReg(n, kRegDbgctrl, dbg)) return false;
    if (!(dbg & kBitCcoMux)) {
        IOLog("BaldurAudio: amp %u PLL lock failed (SYSST %#x, CCO_MUX already divided)\n", n, gLastSysst[n]);
        return false;
    }
    IOLog("BaldurAudio: amp %u PLL mode1 failed (%#x), trying mode2 CCO_MUX toggle\n", n, gLastSysst[n]);
    if (!updateReg(n, kRegDbgctrl, ~kBitCcoMux, 0u)) return false;
    bool ok = pllWait(n);
    if (!updateReg(n, kRegDbgctrl, ~kBitCcoMux, kBitCcoMux)) return false;
    if (ok) {
        IOSleep(2);
        ok = pllWait(n);
    }
    if (!ok) IOLog("BaldurAudio: amp %u PLL mode2 failed (SYSST %#x)\n", n, gLastSysst[n]);
    return ok;
}

bool sysstCheck(unsigned n) {
    unsigned value = 0;
    const bool ng = gAcf.amp[n].noiseGateEnabled;
    for (unsigned i = 0; i < 10; ++i) {
        if (!readReg(n, kRegSysst, value)) return false;
        gLastSysst[n] = value;
        if (aw2308_sysst_ready(value, ng)) return true;
        IOSleep(2);
    }
    IOLog("BaldurAudio: amp %u SYSST %#x (ng=%d)\n", n, value, ng ? 1 : 0);
    return false;
}
} // namespace

void ampsSetAttenuation(unsigned atten) {
    gAtten = aw::clampAttenuation(atten);
}

unsigned ampsAttenuation() {
    return gAtten;
}

void ampsReportDiagnostics(void *ioService) {
    auto *s = static_cast<IOService *>(ioService);
    if (!s) return;
    s->setProperty("PlaybackAcfLoaded", gAcfLoaded ? kOSBooleanTrue : kOSBooleanFalse);
    s->setProperty("PlaybackAcfStatus", gAcfStatus);
    s->setProperty("PlaybackAtten", uint64_t(gAtten), 32);
    s->setProperty("PlaybackAmpCount", uint64_t(gIdentified), 32);
    s->setProperty("PlaybackAmp0Id", uint64_t(gAmpIds[0]), 32);
    s->setProperty("PlaybackAmp1Id", uint64_t(gAmpIds[1]), 32);
    s->setProperty("PlaybackAmp0Sysst", uint64_t(gLastSysst[0]), 32);
    s->setProperty("PlaybackAmp1Sysst", uint64_t(gLastSysst[1]), 32);
    if (gAcfLoaded) {
        s->setProperty("PlaybackAmp0EffVol", uint64_t(aw::attenuatedVolume(gAcf.amp[0].initVolume, gAtten)), 32);
        s->setProperty("PlaybackAmp1EffVol", uint64_t(aw::attenuatedVolume(gAcf.amp[1].initVolume, gAtten)), 32);
    }
}

bool tdmPins(bool enable) {
    if (!enable) {
        for (auto &pin : gI2s) restore(pin);
        return true;
    }
    for (unsigned i = 0; i < 4; ++i) {
        Pin &pin = gI2s[i];
        if (!mapPin(pin, baldur_tdm_pins[i])) {
            tdmPins(false);
            return false;
        }
        // live-fdt i2s0_*_active: function 1, 8 mA (3 << 6), bias-disable (0).
        const unsigned cfg = (pin.ctl & ~0x3ffu) | (3u << 6) | (1u << 2);
        pin.reg.write(0, cfg);
        if (pin.reg.read(0) != cfg) {
            IOLog("BaldurAudio: i2s0 gpio%u writeback mismatch got %#x want %#x\n",
                  baldur_tdm_pins[i], pin.reg.read(0), cfg);
            tdmPins(false);
            return false;
        }
    }
    return true;
}

bool ampsProbeReadOnly() {
    if (!ensureAmpSupply()) return false;
    const bool acfOk = loadAcfFile();
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        Pin rst = {};
        if (mapPin(rst, baldur_amp_reset_pins[n])) {
            IOLog("BaldurAudio: probe-only amp %u rst gpio%u ctl=%#x io=%#x\n",
                  n, baldur_amp_reset_pins[n], rst.ctl, rst.io);
            rst.reg.close();
        }
    }
    if (!ensureBusMapped()) return false;
    unsigned found = 0;
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        unsigned id = 0;
        if (readReg(n, kRegId, id)) {
            gAmpIds[n] = id;
            if (id == BALDUR_AUDIO_AMP_PID) ++found;
        } else {
            gAmpIds[n] = 0;
        }
    }
    finishBurst();
    restore(gBus.sda);
    restore(gBus.scl);
    IOLog("BaldurAudio: read-only amp probe ids=[%#x, %#x] found=%u acf=%s\n",
          gAmpIds[0], gAmpIds[1], found, gAcfStatus);
    return found == BALDUR_AUDIO_AMP_COUNT && acfOk;
}

bool ampsProbe() {
    bool programmed = false;
    gIdentified = 0;
    if (!ensureAmpSupply()) return false;
    if (!loadAcfFile()) return false;
    if (!ensureBusMapped()) return false;
    if (!pulseResets()) goto failed;
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        unsigned id = 0;
        if (!readReg(n, kRegId, id) || id != BALDUR_AUDIO_AMP_PID) {
            gAmpIds[n] = id;
            IOLog("BaldurAudio: amp %u (0x%02x) chip ID %#x (expected %#x)\n",
                  n, baldur_amp_addrs[n], id, BALDUR_AUDIO_AMP_PID);
            goto failed;
        }
        gAmpIds[n] = id;
        ++gIdentified;
    }
    programmed = true;
    for (unsigned n = 0; n < BALDUR_AUDIO_AMP_COUNT; ++n) {
        if (!writeReg(n, kRegId, kSoftResetVal)) goto failed;
        IOSleep(2);
        if (!preset(n)) goto failed;
    }
    finishBurst();
    IOLog("BaldurAudio: 2x AW88461 (0x%02x/0x%02x) ready, Music ACF applied (atten=%u, vol=%u/%u)\n",
          baldur_amp_addrs[0], baldur_amp_addrs[1], gAtten,
          aw::attenuatedVolume(gAcf.amp[0].initVolume, gAtten),
          aw::attenuatedVolume(gAcf.amp[1].initVolume, gAtten));
    return true;
failed:
    if (programmed) ampsOff(nullptr);
    finishBurst();
    restore(gBus.sda);
    restore(gBus.scl);
    gIdentified = 0;
    return false;
}

int ampsOff(void *) {
    if (!gIdentified || !gBus.sda.reg.map) return 0;
    bool ok = true;
    unsigned dummy = 0;
    for (unsigned n = 0; n < gIdentified; ++n) {
        (void)readReg(n, kRegSysint, dummy);
        ok = writeReg(n, kRegSysintm, 0xffffu) && ok;
        ok = updateReg(n, kRegSysctrl, ~(kBitUlsHmute | kBitHmute), kBitUlsHmute | kBitHmute) && ok;
    }
    IOSleep(5); // aw882xx_device_stop 5 ms anti-pop mute settle
    for (unsigned n = 0; n < gIdentified; ++n) {
        ok = updateReg(n, kRegSysctrl, ~kBitI2sTxEn, 0u) && ok;
    }
    IOSleep(1);
    for (unsigned n = 0; n < gIdentified; ++n) {
        ok = updateReg(n, kRegSysctrl, ~(kBitAmppd | kBitPwdn), kBitAmppd | kBitPwdn) && ok;
    }
    finishBurst();
    return ok ? 0 : -1;
}

int ampsOn(void *) {
    if (gIdentified != BALDUR_AUDIO_AMP_COUNT || !gAcfLoaded) return -1;
    unsigned dummy = 0;
    for (unsigned n = 0; n < gIdentified; ++n) {
        if (!updateReg(n, kRegSysctrl, ~kBitPwdn, 0u)) goto failure;
        IOSleep(2);
        if (!pllCheck(n)) goto failure;
        if (!updateReg(n, kRegSysctrl, ~kBitAmppd, 0u)) goto failure;
        IOSleep(1);
        if (!sysstCheck(n)) goto failure;
        if (gAcf.amp[n].txenEnabled) {
            if (!updateReg(n, kRegSysctrl, ~kBitI2sTxEn, kBitI2sTxEn)) goto failure;
        }
    }
    for (unsigned n = 0; n < gIdentified; ++n) {
        if (!updateReg(n, kRegSysctrl, ~kBitUlsHmute, 0u)) goto failure;
        if (!updateReg(n, kRegSysctrl, ~kBitHmute, 0u)) goto failure;
        (void)readReg(n, kRegSysint, dummy);
        if (!writeReg(n, kRegSysintm, gAcf.amp[n].intMask)) goto failure;
    }
    finishBurst();
    return 0;
failure:
    ampsOff(nullptr);
    return -1;
}
} // namespace baldur
