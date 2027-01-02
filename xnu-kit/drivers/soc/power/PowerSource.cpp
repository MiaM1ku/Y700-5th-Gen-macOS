// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-xiaomipad8pro Sm8750Battery.cpp, commit 3365412e.
// Copyright (c) 2026 Leo Zhang. The OPLUS fields report the complete pack.
#include "PowerSource.h"
#include "PowerSourceMap.h"
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

// macOS 27.3's powerd reads the battery per pack and per bank: the pack's BatteryData, then each AppleSmartBatteryBank child's
// (_readPackAndBankBatteryData, every 250 ms while a bank is missing). This pack is one bank.
class AppleSmartBatteryPack : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryPack)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryPack, IOService)
class AppleSmartBatteryBank : public IOService {
    OSDeclareDefaultStructors(AppleSmartBatteryBank)
};
OSDefineMetaClassAndStructors(AppleSmartBatteryBank, IOService)

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)
    AppleSmartBatteryPack *pack = nullptr;
    AppleSmartBatteryBank *bank = nullptr;
    OSString *packSerial = nullptr;
    baldurpower::PackCycles packCycles;
    baldurpower::Reserve reserveState;
    baldurpower::ReserveView reported = {true, false, false, 65535};
    void property(const char *name, OSObject *value) {
        const OSSymbol *key = OSSymbol::withCString(name);
        if (key && value) setPSProperty(key, value);
        OSSafeReleaseNULL(key);
    }
    void number(const char *name, int64_t value) {
        OSNumber *n = OSNumber::withNumber((uint64_t)value, 32);
        property(name, n);
        OSSafeReleaseNULL(n);
    }
    static void adapterNumber(OSDictionary *dict, const char *name, uint32_t value) {
        OSNumber *n = OSNumber::withNumber(value, 32);
        if (n) { dict->setObject(name, n); n->release(); }
    }
    static void telemetryNumber(OSDictionary *dict, const char *name, int64_t value) {
        OSNumber *n = OSNumber::withNumber((uint64_t)value, 64);
        if (n) { dict->setObject(name, n); n->release(); }
    }
    static bool notChargingReasonEnabled() {
        uint32_t enabled = 1;
        if (PE_parse_boot_argn("baldur-power-not-charging-reason", &enabled, sizeof(enabled)))
            return enabled != 0;
        return true;
    }
    void publishNotChargingReason(uint32_t reason, bool charging) {
        number("NotChargingReason", (int64_t)reason);
        // macOS 27.3 powerd BatteryChargingStateManager reads ChargerData["NotChargingReason"] (64-bit).
        if (OSDictionary *charger = OSDictionary::withCapacity(2)) {
            telemetryNumber(charger, "NotChargingReason", (int64_t)reason);
            charger->setObject("IsCharging", charging ? kOSBooleanTrue : kOSBooleanFalse);
            property("ChargerData", charger);
            charger->release();
        }
    }
public:
    void free() override {
        OSSafeReleaseNULL(bank);
        OSSafeReleaseNULL(pack);
        OSSafeReleaseNULL(packSerial);
        IOPMPowerSource::free();
    }
    void initPackSerial() {
        uint32_t baldurBat = 0;
        const bool isBaldur = PE_parse_boot_argn("baldur-battery", &baldurBat, sizeof(baldurBat)) && baldurBat;
        packSerial = OSString::withCString(isBaldur ? "BALDUR-BATTERY-INTERN0" : baldurpower::kPackSerial);
    }
    void registerPack() {
        if (pack) pack->registerService(kIOServiceSynchronous);
        if (bank) bank->registerService(kIOServiceSynchronous);
    }
    static uint32_t familyCode(baldurpower::AdapterKind k) {
        switch (k) {
        case baldurpower::AdapterKind::UsbHost: return kIOPSFamilyCodeUSBHost;
        case baldurpower::AdapterKind::UsbCdp: return kIOPSFamilyCodeUSBChargingPortDownstream;
        case baldurpower::AdapterKind::Dedicated:
        case baldurpower::AdapterKind::QuickCharge: return kIOPSFamilyCodeUSBChargingPortDedicated;
        case baldurpower::AdapterKind::Supervooc: return kIOPSFamilyCodeUSBCBrick;
        case baldurpower::AdapterKind::UsbPd:
        case baldurpower::AdapterKind::UsbPdPps: return kIOPSFamilyCodeUSBCPD;
        case baldurpower::AdapterKind::TypeC: return kIOPSFamilyCodeUSBCTypeC;
        case baldurpower::AdapterKind::None: default: return kIOPSFamilyCodeDisconnected;
        }
    }
    void adapter(const baldurpower::PowerValues &p) {
        OSDictionary *details = OSDictionary::withCapacity(10);
        if (!details) return;
        if (p.online) {
            adapterNumber(details, kIOPMPSAdapterDetailsFamilyKey, familyCode(p.adapterKind));
            adapterNumber(details, kIOPMPSAdapterDetailsVoltage, p.mv);
            adapterNumber(details, kIOPMPSAdapterDetailsAmperageKey, p.ma);
            adapterNumber(details, kIOPMPSAdapterDetailsWattsKey, p.watts);
            adapterNumber(details, kIOPMPSAdapterDetailsPMUConfigurationKey, p.ma);
            adapterNumber(details, kIOPMPSAdapterDetailsIDKey, 0);
            details->setObject("IsWireless", kOSBooleanFalse);
            if (p.description && p.description[0]) {
                if (OSString *desc = OSString::withCString(p.description)) {
                    details->setObject(kIOPMPSAdapterDetailsDescriptionKey, desc);
                    desc->release();
                }
            }
            if (p.hvcCount) {
                if (OSArray *menu = OSArray::withCapacity(p.hvcCount)) {
                    for (unsigned i = 0; i < p.hvcCount; ++i) {
                        if (OSDictionary *entry = OSDictionary::withCapacity(3)) {
                            adapterNumber(entry, "Index", i);
                            adapterNumber(entry, "MaxCurrent", p.hvcMenu[i].maxMa);
                            adapterNumber(entry, "MaxVoltage", p.hvcMenu[i].maxMv);
                            menu->setObject(entry);
                            entry->release();
                        }
                    }
                    details->setObject("UsbHvcMenu", menu);
                    adapterNumber(details, "UsbHvcHvcIndex", p.hvcIndex);
                    menu->release();
                }
            }
        }
        property("AdapterContractKnown", p.contractKnown ? kOSBooleanTrue : kOSBooleanFalse);
        property(kIOPMPSAdapterDetailsKey, details);
        if (OSArray *raw = OSArray::withCapacity(p.online ? 1 : 0)) {
            if (p.online) raw->setObject(details);
            property("AppleRawAdapterDetails", raw);
            raw->release();
        }
        details->release();
    }
    void powerTelemetry(const baldurpower::PowerValues &p) {
        OSDictionary *telemetry = OSDictionary::withCapacity(5);
        if (!telemetry) return;
        if (p.valid) {
            telemetryNumber(telemetry, "SystemVoltageIn", (int64_t)p.systemVoltageInMv);
            telemetryNumber(telemetry, "SystemCurrentIn", (int64_t)p.systemCurrentInMa);
            telemetryNumber(telemetry, "SystemPowerIn", (int64_t)p.systemPowerInMw);
            telemetryNumber(telemetry, "BatteryPower", p.batteryPowerMw);
            telemetryNumber(telemetry, "SystemLoad", (int64_t)p.systemLoadMw);
        }
        property("PowerTelemetryData", telemetry);
        telemetry->release();
    }
    bool apply(const PbmState &b, const Sm8750ChargeContract &c, const baldurpower::ChargeView &view, uint64_t now) {
        bool newPack = false;
        const int32_t *v = b.value;
        uint32_t baldurBat = 0;
        const bool isBaldur = PE_parse_boot_argn("baldur-battery", &baldurBat, sizeof(baldurBat)) && baldurBat;
        auto p = baldurpower::mapPower(b, c, view, now, false);
        packCycles.update(p.hasCycleCount, p.cycleCount);
        // Development only (never in the default boot-args): baldur-battery-percent=N reports N % in place of the
        // gauge, to test the low-battery path without draining the pack. Voltage, current and charge stay the gauge's.
        uint32_t testPercent = 0;
        if (PE_parse_boot_argn("baldur-battery-percent", &testPercent, sizeof(testPercent)) && testPercent <= 100) {
            p.percent = testPercent;
            number("TestPercent", testPercent);
        }
        const bool online = p.online;
        const int64_t net = -(int64_t)v[PbmCurrent];
        const bool charging = p.charging;
        setBatteryInstalled(v[PbmPresent] != 0);
        const auto r = baldurpower::reserve(reserveState, p, now);
        setExternalConnected(r.external);
        setExternalChargeCapable(online && ((pagani_bm_has(&b, PbmUsbCurrent) && v[PbmUsbCurrent] > 0)
            || (pagani_bm_has(&b, PbmUsbCurrentMax) && v[PbmUsbCurrentMax] > 0)
            || charging || (sm8750_contract_status_fresh(&c, now) && c.connected && c.sink)));
        setIsCharging(charging);
        const auto ncr = baldurpower::evaluateNotChargingReason(b, p, view, notChargingReasonEnabled());
        if (ncr.publish) publishNotChargingReason(ncr.reason, charging);
        setAtWarnLevel(r.warn);
        setAtCriticalLevel(r.critical);
        OSString *device = OSString::withCString(isBaldur ? "baldur-battmgr" : "oplus-battmgr");
        OSString *manufacturer = OSString::withCString(isBaldur ? "Lenovo" : "OnePlus");
        property("DeviceName", device); property("Manufacturer", manufacturer);
        if (packSerial) property("Serial", packSerial);
        OSSafeReleaseNULL(device); OSSafeReleaseNULL(manufacturer);
        setCurrentCapacity((unsigned)p.percent);
        setMaxCapacity(100);
        setVoltage(v[PbmVoltage] / 1000);
        setAmperage((int)(net / 1000));
        number("InstantAmperage", net / 1000);
        number("Temperature", v[PbmTemperature]);
        if (OSDictionary *batteryData = OSDictionary::withCapacity(17)) {
            telemetryNumber(batteryData, "Temperature", (int64_t)v[PbmTemperature]);
            telemetryNumber(batteryData, "VirtualTemperature", (int64_t)v[PbmTemperature]);
            adapterNumber(batteryData, "Voltage", (uint32_t)p.voltageMv);
            adapterNumber(batteryData, "StateOfCharge", (uint32_t)p.percent);
            adapterNumber(batteryData, "DesignCapacity", (uint32_t)p.designMah);
            adapterNumber(batteryData, "FullChargeCapacity", (uint32_t)p.fullMah);
            adapterNumber(batteryData, "MaxCapacity", (uint32_t)p.fullMah);
            adapterNumber(batteryData, "RemainingCapacity", (uint32_t)p.rawMah);
            adapterNumber(batteryData, "NominalChargeCapacity", (uint32_t)p.fullMah);
            adapterNumber(batteryData, "AppleRawCurrentCapacity", (uint32_t)p.rawMah);
            adapterNumber(batteryData, "AppleRawMaxCapacity", (uint32_t)p.fullMah);
            adapterNumber(batteryData, "AvgTimeToEmpty", p.toEmpty);
            telemetryNumber(batteryData, "AverageCurrent", (int64_t)p.amperageMa);
            telemetryNumber(batteryData, "InstantAmperage", (int64_t)p.amperageMa);
            adapterNumber(batteryData, "FullyCharged", p.full ? 1u : 0u);
            if (packCycles.known) adapterNumber(batteryData, "CycleCount", packCycles.count);
            if (packSerial) batteryData->setObject("Serial", packSerial);
            property("BatteryData", batteryData);
            if (pack) {
                pack->setProperty("BatteryData", batteryData);
                bank->setProperty("BatteryData", batteryData);
            } else if (packSerial && packCycles.known) {
                AppleSmartBatteryPack *candidate = OSTypeAlloc(AppleSmartBatteryPack);
                AppleSmartBatteryBank *child = OSTypeAlloc(AppleSmartBatteryBank);
                if (candidate && candidate->init() && child && child->init() &&
                    candidate->setProperty("ID", (uint64_t)0, 32) &&
                    candidate->setProperty("BankCount", (uint64_t)1, 32) &&
                    candidate->setProperty("BatteryData", batteryData) &&
                    child->setProperty("ID", (uint64_t)0, 32) &&
                    child->setProperty("BatteryData", batteryData) &&
                    child->attach(candidate) && candidate->attach(this)) {
                    pack = candidate;
                    bank = child;
                    newPack = true;
                } else {
                    OSSafeReleaseNULL(child);
                    OSSafeReleaseNULL(candidate);
                }
            }
            batteryData->release();
        }
        number("DesignCapacity", v[PbmDesign] / 1000);
        number("AppleRawCurrentCapacity", v[PbmChargeCounter] / 1000);
        number("AppleRawMaxCapacity", v[PbmFull] / 1000);
        number("NominalChargeCapacity", v[PbmFull] / 1000);
        if (packCycles.known) setCycleCount((int)packCycles.count);
        number("AvgTimeToFull", p.toFull);
        number("AvgTimeToEmpty", p.toEmpty);
        setTimeRemaining(r.remaining);
        property("FullyCharged", p.full ? kOSBooleanTrue : kOSBooleanFalse);
        property("AppleRawExternalConnected", online ? kOSBooleanTrue : kOSBooleanFalse);
        property("built-in", kOSBooleanTrue);
        property("TelemetryValid", kOSBooleanTrue);
        adapter(p);
        powerTelemetry(p);
        clock_sec_t sec; clock_usec_t usec;
        clock_get_calendar_microtime(&sec, &usec);
        if (sec > 0) number("UpdateTime", sec);
        if (r.external != reported.external || r.critical != reported.critical)
            IOLog("BaldurPower: battery %lld%%, %d mA: %s%s\n", p.percent, p.amperageMa,
                  r.external ? "external power" : online ? "on battery, the source does not carry the load" : "on battery",
                  r.critical ? ", critical: emergency sleep" : "");
        reported = r;
        // As AppleSmartBattery does on every poll at the critical level: IOPMrootDomain drops the repeats.
        if (r.critical)
            if (IOPMrootDomain *root = getPMRootDomain()) root->receivePowerNotification(kIOPMPowerEmergency);
        return newPack;
    }
    void stale() {
        reserveState = {};
        property("TelemetryValid", kOSBooleanFalse);
        if (notChargingReasonEnabled()) publishNotChargingReason(baldurpower::kNotChargingReasonNone, false);
        adapter({});
        powerTelemetry({});
        updateStatus();
    }
    void wake() { reserveState = {}; }
};
OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace baldurpower {
static AppleSmartBattery *published;

void invalidate() { if (published) published->stale(); }
void wake() { if (published) published->wake(); }

bool publish(IOService *owner, const PbmState &b, const Sm8750ChargeContract &c, const ChargeView &view, uint64_t now) {
    const int fields[] = {PbmStatus, PbmPresent, PbmCapacity, PbmVoltage, PbmCurrent, PbmTemperature,
                          PbmChargeCounter, PbmDesign, PbmFull, PbmUsbOnline};
    for (int field : fields) if (!pagani_bm_has(&b, field)) return false;
    const auto mapped = mapPower(b, c, view, now);
    if (!mapped.valid) {
        static uint32_t invalidLogs = 0;
        if (invalidLogs < 4) {
            ++invalidLogs;
            IOLog("BaldurPower: invalid telemetry sample: pct=%lld full=%lld design=%lld raw=%lld mv=%lld ma=%d\n",
                  mapped.percent, mapped.fullMah, mapped.designMah, mapped.rawMah, mapped.voltageMv, mapped.amperageMa);
        }
        return false;
    }
    if (published) {
        const bool newPack = published->apply(b, c, view, now);
        if (newPack) published->registerPack();
        published->updateStatus();
        return true;
    }
    AppleSmartBattery *battery = OSTypeAlloc(AppleSmartBattery);
    if (!battery || !battery->init()) { OSSafeReleaseNULL(battery); return false; }
    battery->initPackSerial();
    if (!battery->attach(owner)) { battery->release(); return false; }
    const bool newPack = battery->apply(b, c, view, now);
    if (newPack) battery->registerPack();
    battery->updateStatus();
    published = battery;
    battery->registerService();
    IOLog("BaldurPower: AppleSmartBattery published: %lld%% %lld mV %d mA full=%lld design=%lld temp=%d online=%d charging=%d\n",
          mapped.percent, mapped.voltageMv, mapped.amperageMa, mapped.fullMah, mapped.designMah,
          b.value[PbmTemperature], mapped.online ? 1 : 0, mapped.charging ? 1 : 0);
    return true;
}
}
