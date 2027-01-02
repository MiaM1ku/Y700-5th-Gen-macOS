// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750UsbHost: USB host mode and the Type-C port of piano (SM8750: the DWC3 at usb@a600000 as an xHCI, the QMP USB3/DP combo PHY,
// the WCD9395 SBU switch, the PMIH010x Type-C block, the DSP's UCSI and port notifications) for macOS 27, native at EL1.
// Design, the macOS-side verdict, the ladder and the test plan: docs/drivers/usb-host.md. Facts and their sources: UsbHostHw.h.
// This is level 1 only, separate from Sm8750Dwc3 (the device-mode debug console, which keeps the controller):
//   sm8750-usbhost=1  a read-only survey, logged as "Sm8750UsbHost: ..." lines: the Type-C state (PMIC Type-C block and the eUSB2
//                    repeater over the SPMI observer channel), the USB power
//                    domains and clocks, the DWC3 role (GCTL.PRTCAPDIR), PHY and glue words, the xHCI capability words (only with
//                    the core powered and clocked), the xHCI operational/port words and extended capabilities (only in host/OTG
//                    mode), the QMP PHY's Type-C mux and PCS words (only with its power domain and clocks on), and the role the
//                    policy of docs/drivers/usb-host.md section 6 would choose
//   sm8750-usbhost=2  the same, then a watch: the Type-C state, the core's role and the PHY's mux re-read every
//                    sm8750-usbhost-period ms for sm8750-usbhost-watch s; a line for every change (plug, unplug, orientation)
// Levels 1 and 2 write nothing: every MMIO access is a load (UsbHostSurvey.h has no store); the only store is the SPMI observer
// channel's read command (package/Sm8750Power/SpmiObserver.h), as Sm8750Power's level 1. Not read: the WCD9395 (an I2C transaction
// needs the pins and the QUP engine set up), the DSP (UCSI and port notifications need Sm8750Power's level 2), the M31 PHY
// (Sm8750Dwc3's probe reads it). Without sm8750-usbhost the driver declines in probe() and maps nothing.
//   sm8750-usbhost=5  (H5) the survey, then host mode with our own minimal xHCI probe (XhciHost.h, host-tested): the SMMU stream
//                    0x40 through a bypass bank (Sm8750Dwc3's SmmuStream.h; in start(), on the matching thread), the DWC3 switched
//                    to host (the device controller stopped, the VBUS/session override cleared and the UTMI clock selected as the
//                    PIPE clock only with the glue clocks re-read on, DCTL.CSFTRST, PRTCAPDIR host), halt + HCRST, a command ring and
//                    an event ring in a non-cacheable DMA region, a No-Op command (completion code 1, its TRB's address), the root
//                    ports' power and connection, optionally a USB 2 port reset; a port watch; then halt + HCRST, and with
//                    sm8750-usbhost-back=S back to device mode after S s. Polled: no interrupt is enabled.
//   sm8750-usbhost=6  (H6 preparation, path A1) the same switch (and by default the No-Op probe first), then Apple's own AppleUSBXHCI
//                    on our Sm8750UsbHostNub (QcomDwc3's nub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0
//                    over SPI 133 or polled) through the codeless personality of tooling/k27/kext/Sm8750UsbHostStack.json, with the
//                    stream 0x40 identity-mapped write-back (SmmuIdentity.h) for coherency; the host stack's resource gate
//                    Sm8750UsbHostStack published first (the stack is linked only with SM8750_USBHOST_STACK=1, and its
//                    IOResources personalities wait for that gate). With sm8750-usbhost-a2=1 the client is **our own**
//                    Sm8750XhciHost instead (path A2: package/Sm8750XhciHost, three overrides of the collection's AppleUSBXHCI -
//                    always-on power, and the 64-bit register read/write pair a DWC3 needs; linked with SM8750_USBHOST_A2=1,
//                    whose collection has no A1 personality, so only one client can ever match the nub).
// Levels 5 and 6 refuse while Sm8750Dwc3 owns the controller (sm8750-usb >= 2), except level 5 with sm8750-usbhost-back=S and a
// sm8750-usb-delay that starts Sm8750Dwc3's takeover at least 30 s after the host session ends (a hand-off by time, no Sm8750Dwc3 code).
// Other arguments: sm8750-usbhost-delay=S (wait first, default 0), sm8750-usbhost-xhci=0|1|2 (default 1; 2 walks the xHCI registers
// in device mode too), sm8750-usbhost-qmp=0 (skip the PHY), sm8750-usbhost-spmi=0|1 (default 1, 0 when sm8750-power is set: Sm8750Power
// reads the same Type-C block on its own schedule and one observer channel serves one reader at a time), sm8750-usbhost-watch=S
// (default 300; at levels 5/6 the host session's port watch), sm8750-usbhost-period=MS (default 1000, at least 100); levels 5/6:
// sm8750-usbhost-back=S (0: stay in host mode), -csr=0|1|2 (GCTL soft reset: never, always, Linux's rule; default 2), -utmi=0|1
// (default 1), -reset=0|1 (a connected USB 2 port reset, default 0), -smmu=0|1|2 (none, bypass, identity; default 1 at level 5,
// 2 at level 6), -slots=N (default 8); level 6: -attach=0|1|2 (nub only, the personality, a direct allocation; default 1),
// -irq=0|1 (polled, SPI 133; default 1; -attach=3 tries the personality and then the allocation, one boot for both),
// -probe=0|1 (our No-Op probe before Apple's driver, default 1), -a2=0|1 (default 0:
// Apple's class itself; 1: our Sm8750XhciHost subclass, which needs a SM8750_USBHOST_A2=1 collection).
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <LogLine.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include "ControllerLoan.h"
#include "UsbDomain.h"
#include "UsbHostSurvey.h"
#include "XhciHost.h"
#include "SmmuIdentity.h"
#include <Sm8750SmmuLock.h>
#include "AppleDmaReadback.h"
#include "HostTrace.h"
#include "BaldurHostPollPolicy.h"
#include "NubInterrupt.h"
#include "BaldurHostSleep.h"
#include "BaldurUsb30Cold.h"
#include "SmmuStream.h"
#include "ChargerPmic.h"
#include "Sm8750Irq.h"
#include "UcsiClient.h"       // levels 3/4: the UCSI client (H4)
#include "PortRole.h"         // the witnesses and the role switch
#include "BaldurUsbMux.h"     // SM8850 GPIO 30 dual USB-C arbitration
#include "UsbHandoff.h"       // Sm8750Dwc3's side of the hand-off (package/Sm8750Dwc3)
#include <Sm8750UsbcContract.h>   // Sm8750Power's USB-C relay (UCSI)
#include <Sm8750AdspContract.h>   // Sm8750Power's USB-C port events (the port notifications, read only)

SYSCTL_DECL(_kern);

using namespace sm8750usbhost;
using sm8750power::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t sm8750_usbhost_stage = 0;
// The kernel's serialized PMIC SDAM access (the boot stages and the sleep forensics use it too).
int sm8750_sdam_read8(uint16_t ppid, uint8_t reg, uint8_t *val);
int sm8750_sdam_write8(uint16_t ppid, uint8_t reg, uint8_t val);
// The same write for the panic flow: it gives up when the SPMI lock stays taken for 2 ms (a CPU the panic stopped holds it).
int sm8750_sdam_write8_now(uint16_t ppid, uint8_t reg, uint8_t val);
}

namespace {

struct Args {
  uint32_t level, delay, xhci, qmp, spmi, watch, period;
  uint32_t diagnosticSeconds, back, csr, utmi, reset, smmu, slots, attach, irq, probe, a2;   // levels 5 and 6 (a2: our own subclass, path A2)
  uint32_t handoff, debounce, uor;                                    // levels 3 and 4
  uint32_t baldur;                                                    // SM8850 (baldur) board mode
  uint32_t baldurPm;                                                  // baldur-usbhost-pm=1 (default): teardown/restore across s2idle
  uint32_t usbIdleOpt;                                                // baldur-usb-idle-opt=1 (default): skip empty-port fast-poll rearm
  int32_t usbPort;                                                    // baldur-usb-port: 0=bottom, 1=side, -1=auto
  uint32_t roleOverride;                                              // sm8750-usb-role: 0=auto, 1=device, 2=host
};
Args gArgs;
uint64_t gHostDeadline;
IOService *gSelfService;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

bool dtCompatibleHas(IORegistryEntry *entry, const char *needle)
{
  if (!entry) return false;
  OSData *compat = OSDynamicCast(OSData, entry->getProperty("compatible"));
  if (!compat) return false;
  const char *p = static_cast<const char *>(compat->getBytesNoCopy());
  const unsigned len = compat->getLength();
  if (!p || !len) return false;
  for (unsigned i = 0; i < len;) {
    const unsigned n = unsigned(strnlen(p + i, len - i));
    if (strcmp(p + i, needle) == 0) return true;
    i += n + 1;
  }
  return false;
}

bool detectBaldur(IOService *provider = nullptr)
{
  if (bootArg("baldur-usbhost", 0) || bootArg("baldur-usb", 0) || bootArg("baldur-battery", 0)) return true;
  if (dtCompatibleHas(provider, "lenovo,baldur") || dtCompatibleHas(provider, "qcom,kaanapali")) return true;
  IORegistryEntry *root = IORegistryEntry::fromPath("/", gIODTPlane);
  const bool hit = dtCompatibleHas(root, "lenovo,baldur") || dtCompatibleHas(root, "qcom,kaanapali");
  if (root) root->release();
  return hit;
}

void readArgs(IOService *provider = nullptr)
{
  gArgs.level = bootArg("sm8750-usbhost", 0);
  gArgs.delay = bootArg("sm8750-usbhost-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.xhci = bootArg("sm8750-usbhost-xhci", 1);
  if (gArgs.xhci > 2) gArgs.xhci = 2;
  gArgs.qmp = bootArg("sm8750-usbhost-qmp", 1);
  gArgs.spmi = bootArg("sm8750-usbhost-spmi", 0);
  gArgs.watch = bootArg("sm8750-usbhost-watch", 300);
  if (gArgs.watch > 3600) gArgs.watch = 3600;
  gArgs.period = bootArg("sm8750-usbhost-period", 1000);
  if (gArgs.period < 100) gArgs.period = 100;
  if (gArgs.period > 60000) gArgs.period = 60000;
  gArgs.diagnosticSeconds = bootArg("sm8750-usbhost-diagnostic-seconds", 60);
  gArgs.back = bootArg("sm8750-usbhost-back", 0);
  if (gArgs.back > 3600) gArgs.back = 3600;
  gArgs.csr = bootArg("sm8750-usbhost-csr", 2);
  if (gArgs.csr > 2) gArgs.csr = 2;
  gArgs.utmi = bootArg("sm8750-usbhost-utmi", 1) != 0;
  gArgs.reset = bootArg("sm8750-usbhost-reset", 0) != 0;
  gArgs.smmu = bootArg("sm8750-usbhost-smmu", gArgs.level == 6 ? 2 : 1);
  if (gArgs.smmu > 2) gArgs.smmu = 2;
  gArgs.slots = bootArg("sm8750-usbhost-slots", 8);
  if (gArgs.slots < 1) gArgs.slots = 1;
  if (gArgs.slots > 255) gArgs.slots = 255;
  gArgs.attach = bootArg("sm8750-usbhost-attach", 1);   // 0 nub only, 1 the personality, 2 an allocation by name, 3 one then the other
  if (gArgs.attach > 3) gArgs.attach = 1;
  gArgs.irq = bootArg("sm8750-usbhost-irq", 1) != 0;
  gArgs.probe = bootArg("sm8750-usbhost-probe", 1) != 0;
  // sm8750-usbhost-a2=1 (level 6): the controller class is our own Sm8750XhciHost (path A2: three overrides of the collection's
  // AppleUSBXHCI, docs/drivers/usb-host.md §5.4), linked only into a SM8750_USBHOST_A2=1 collection. 0: Apple's class itself (A1).
  gArgs.a2 = bootArg("sm8750-usbhost-a2", 0) != 0;
  gArgs.handoff = bootArg("sm8750-usbhost-handoff", 0);   // levels 3/4: 0 the decision only, 5 host with our probe, 6 with Apple's xHCI
  if (gArgs.handoff != 5 && gArgs.handoff != 6) gArgs.handoff = 0;
  gArgs.debounce = bootArg("sm8750-usbhost-debounce", 1000);
  if (gArgs.debounce > 10000) gArgs.debounce = 10000;
  gArgs.uor = bootArg("sm8750-usbhost-uor", 0);           // level 4: SET_UOR once per generation (1 DFP, 2 UFP); a test switch
  if (gArgs.uor > 2) gArgs.uor = 0;
  gArgs.baldur = detectBaldur(provider) ? 1u : 0u;
  gArgs.baldurPm = bootArg("baldur-usbhost-pm", 1) != 0;
  gArgs.usbIdleOpt = bootArg("baldur-usb-idle-opt", 1) != 0;
  char portText[16] = {};
  gArgs.usbPort = -1;
  if (PE_parse_boot_arg_str("baldur-usb-port", portText, sizeof portText)) {
    if (portText[0] == '0' && !portText[1]) gArgs.usbPort = 0;
    else if (portText[0] == '1' && !portText[1]) gArgs.usbPort = 1;
  }
  char roleText[16] = {};
  gArgs.roleOverride = 0;
  if (PE_parse_boot_arg_str("sm8750-usb-role", roleText, sizeof roleText)) {
    if ((roleText[0] == '1' && !roleText[1]) || strcmp(roleText, "device") == 0) gArgs.roleOverride = 1;
    else if ((roleText[0] == '2' && !roleText[1]) || strcmp(roleText, "host") == 0) gArgs.roleOverride = 2;
  }
  if (gArgs.handoff && (gArgs.level == 3 || gArgs.level == 4)) {
    gArgs.smmu = bootArg("sm8750-usbhost-smmu", 2);
    if (gArgs.smmu > 2) gArgs.smmu = 2;
  }
}
// The level that runs: 1 and 2 (read only), 3 (the port notifications), 4 (the UCSI client too), 5 (our xHCI probe), 6 (Apple's xHCI
// on our nub); anything else runs as 2.
uint32_t runLevel(uint32_t level) { return level >= 1 && level <= 6 ? level : 2; }

// One log line, through the shared splitter (LogLine.h): a line longer than the console keeps goes out in pieces.
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  baldur_log::vlogf("Sm8750UsbHost: ", fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_usbhost_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Explicit ldr/str, as the other piano kexts (a store's value always in a register, never the zero register: Qualcomm's trapped
// MMIO). At levels 1 and 2 the only str is the SPMI observer command (ioWr below); levels 5 and 6 store through store().
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// The survey decides which addresses it loads (UsbHostSurvey.h, host-tested); a page is mapped the first time one of its words is
// loaded (Sm8750Audio's scheme).
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}
// Levels 5 and 6 only (XhciHost.h decides what and when), each store followed by a dsb.
void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------ SPMI (read only)
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv;

bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" ::"r"(value), "r"(windowBase(w) + offset) : "memory");
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const sm8750power::Io gIo = {nullptr, ioRd, ioWr, ioDelay};

struct Spmi {
  bool up = false;
  sm8750power::Arbiter arbiter;
  sm8750power::ChargerLayout charger;
  int repeaterApid = -1;
};
Spmi gSpmi;

bool spmiByte(int apid, uint8_t reg, uint8_t &value)
{
  return sm8750power::spmiRead(gIo, apid, reg, &value, 1) == sm8750power::ReadResult::ok;
}

bool spmiUp()
{
  using namespace sm8750power;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map");
    return false;
  }
  gSpmi.arbiter = spmiArbiter(gIo);
  if (!gSpmi.arbiter.v7) {
    note("spmi: arbiter version %#x, %u APIDs: not the v7 layout, not read", gSpmi.arbiter.version, gSpmi.arbiter.count);
    return false;
  }
  gSpmi.charger = discoverCharger(gIo, gSpmi.arbiter);
  if (!gSpmi.charger.found) {
    note("spmi: charger PMIC: %s", gSpmi.charger.why);
    return false;
  }
  gSpmi.repeaterApid = spmiFindApid(gIo, gSpmi.arbiter, uint16_t(sm8750hw::kRepeaterPpid)).apid;
  note("spmi: arbiter %#x, %u APIDs; PMIH010x model %#x, charger %#x (subtype %#x), Type-C block %#x (APID %d, owner EE %u); "
       "eUSB2 repeater APID %d",
       gSpmi.arbiter.version, gSpmi.arbiter.count, gSpmi.charger.model, gSpmi.charger.charger.address, gSpmi.charger.subtype,
       gSpmi.charger.typec.address, gSpmi.charger.typec.apid, gSpmi.charger.typec.owner, gSpmi.repeaterApid);
  return true;
}

Typec readTypec()
{
  Typec t;
  if (!gSpmi.up) return t;
  const int a = gSpmi.charger.typec.apid;
  uint8_t six[6] = {};
  if (sm8750power::spmiRead(gIo, a, kTcSnkStatus, six, 6) != sm8750power::ReadResult::ok) return t;
  t.snk = six[0];
  t.src = six[2];
  t.smState = six[3];
  t.smStatus = six[4];
  t.misc = six[5];
  t.ok = spmiByte(a, kTcLegacy, t.legacy) && spmiByte(a, kTcUusb, t.uusb) && spmiByte(a, kTcRtStatus, t.rt) &&
         spmiByte(a, kTcModeCfg, t.mode) && spmiByte(a, kTcVconn, t.vconn) && spmiByte(a, kTcCcout, t.ccout);
  return t;
}

// ------------------------------------------------------------------------------------------------------------- the report
void reportClocks(const Clocks &c)
{
  note("GCC usb30 gdsc %08x master %08x sleep %08x mock_utmi %08x cfg_noc_axi %08x aggre_axi %08x: core %s", c.usb30Gdsc, c.master,
       c.sleep, c.mockUtmi, c.cfgNoc, c.aggre, c.coreOn ? "powered and clocked" : "NOT powered/clocked (its registers are not loaded)");
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x; TCSR clkref usb2 %08x usb3 %08x: QMP PHY %s", c.phyGdsc, c.aux,
       c.comAux, c.pipe, c.clkrefUsb2, c.clkrefUsb3, c.phyOn ? "powered and clocked" : "NOT powered/clocked (not loaded)");
}

void reportCore(const Core &k)
{
  if (!k.read) {
    note("DWC3: not read (the core is not powered/clocked)");
    return;
  }
  note("DWC3 %s GSNPSID %08x GVERSION %08x: GCTL %08x PRTCAPDIR %u = %s%s, GSTS %08x (current mode %s)", ipName(k.gsnpsid), k.gsnpsid,
       k.gversion, k.gctl, prtcap(k.gctl), prtcapName(prtcap(k.gctl)), (k.gctl & kGctlCoreSoftReset) ? ", core soft reset held" : "",
       k.gsts, (k.gsts & kGstsCurmodMask) == 1 ? "host" : (k.gsts & kGstsCurmodMask) == 0 ? "device" : "other");
  note("DWC3 GUSB2PHYCFG %08x (susphy %u enblslpm %u) GUSB3PIPECTL %08x (susphy %u ux_exit_px %u dis_rxdet_inp3 %u) GUCTL %08x "
       "GSBUSCFG0 %08x; device DCTL %08x DSTS %08x",
       k.gusb2phycfg, (k.gusb2phycfg & kGusb2PhySusphy) != 0, (k.gusb2phycfg & kGusb2PhyEnblslpm) != 0, k.gusb3pipectl,
       (k.gusb3pipectl & kGusb3PipeSusphy) != 0, (k.gusb3pipectl & kGusb3PipeUxExitPx) != 0,
       (k.gusb3pipectl & kGusb3PipeDisRxDetInP3) != 0, k.guctl, k.gsbuscfg0, k.dctl, k.dsts);
  note("QSCRATCH general %08x (UTMI clock as PIPE clock: %s) hs_phy %08x ss_phy %08x: VBUS/session override %u of 3 bits (%s)",
       k.qsGeneral, utmiAsPipe(k) ? "yes" : "no", k.qsHsPhy, k.qsSsPhy, vbusOverride(k),
       vbusOverride(k) == 3 ? "device role" : vbusOverride(k) == 0 ? "host role or untouched" : "mixed");
}

void reportXhci(const Xhci &x)
{
  if (!x.caps) {
    note("xHCI: not read (%s)", x.why);
    return;
  }
  note("xHCI caps %08x %08x %08x %08x %08x %08x %08x %08x: %s", x.cap[0], x.cap[1], x.cap[2], x.cap[3], x.cap[4], x.cap[5],
       x.cap[6], x.cap[7], x.sane ? "an xHCI" : "NOT an xHCI's (nothing followed)");
  if (!x.sane) return;
  note("xHCI version %x.%02x, caplength %#x, %u slots, %u interrupters, %u ports, AC64 %u CSZ %u PPC %u, xECP %#x, doorbells %#x, "
       "runtime %#x",
       x.hciVersion >> 8, x.hciVersion & 0xff, x.capLength, x.maxSlots, x.maxIntrs, x.maxPorts, x.ac64, x.csz, x.ppc, x.xecp * 4,
       x.dbOff, x.rtsOff);
  if (!x.walked) {
    note("xHCI: operational and port registers not read (%s)", x.why);
    return;
  }
  note("xHCI USBCMD %08x USBSTS %08x (%s%s%s) PAGESIZE %08x CONFIG %08x", x.usbCmd, x.usbSts, (x.usbSts & kUsbStsHalted) ? "halted" : "running",
       (x.usbSts & kUsbStsCnr) ? ", not ready" : "", (x.usbSts & kUsbStsHce) ? ", host controller error" : "", x.pageSize, x.config);
  char ids[160];
  size_t n = 0;
  ids[0] = 0;
  for (unsigned i = 0; i < x.xcapCount && n < sizeof ids; ++i)
    n += size_t(snprintf(ids + n, sizeof ids - n, "%s%u %s", i ? ", " : "", x.xcapIds[i], xcapName(x.xcapIds[i])));
  note("xHCI extended capabilities: %s%s%s", ids, *x.why ? "; " : "", x.why);
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    note("xHCI protocol USB %x.%02x (name %08x): ports %u..%u", p.major, p.minor, p.name, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset);
  }
  for (unsigned i = 0; i < x.portCount; ++i) {
    const uint32_t v = x.portsc[i];
    note("xHCI port %u PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s", i + 1, v,
         (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0, (v & kPortOca) != 0, portLinkState(v),
         speedName(portSpeed(v)));
  }
}

void reportQmp(const Qmp &q, const Clocks &c)
{
  if (!q.read) {
    note("QMP combo PHY: not read (%s)", gArgs.qmp ? (c.phyOn ? "?" : "its power domain or clocks are off") : "sm8750-usbhost-qmp=0");
    return;
  }
  note("QMP DP_COM mode %08x (%s) sw_reset %08x power_down %08x swi %08x typec %08x (%s, %s) typec_pwrdn %08x reset_ovrd %08x",
       q.phyMode, qmpModeName(q.phyMode), q.swReset, q.powerDown, q.swi, q.typec,
       (q.typec & kTypecPortSelectMux) ? "software lane select" : "lane select from the PHY's own input",
       orientationName(qmpOrientation(q.typec)), q.typecPwrdn, q.resetOvrd);
  note("QMP USB3 PCS sw_reset %08x status1 %08x (%s) power_down %08x start %08x; DP PHY pd_ctl %08x mode %08x", q.pcsSwReset,
       q.pcsStatus1, (q.pcsStatus1 & kPcsPhyStatus) ? "PHY not ready" : "PHY ready", q.pcsPowerDown, q.pcsStart, q.dpPdCtl, q.dpMode);
}

void reportTypec(const Typec &t, const TypecView &v)
{
  if (!t.ok) {
    note("Type-C: not read (%s)", gArgs.spmi ? "the SPMI read failed" : "sm8750-usbhost-spmi=0");
    return;
  }
  note("Type-C snk %02x src %02x sm_state %02x sm_status %02x misc %02x legacy %02x u_usb %02x rt %02x mode %02x (%s) vconn %02x ccout %02x",
       t.snk, t.src, t.smState, t.smStatus, t.misc, t.legacy, t.uusb, t.rt, t.mode, portModeName(t.mode), t.vconn, t.ccout);
  if (!v.attached) {
    note("Type-C: nothing attached%s%s", v.vbus ? " (VBUS detected)" : "", v.water ? ", water detected" : "");
    return;
  }
  note("Type-C: attached on CC%u, %s: %s%s; VBUS %s%s%s", v.cc, v.sourceMode ? "we are the source" : "we are the sink",
       partnerName(v.partner), v.rpMa ? (v.rpMa == 3000 ? ", Rp 3.0 A" : v.rpMa == 1500 ? ", Rp 1.5 A" : ", Rp default USB") : "",
       v.vbus ? "detected" : "absent", (t.smStatus & kSmVsafe5v) ? " (vSafe5V)" : "", v.vbusError ? ", VBUS error" : "");
}

void reportRepeater()
{
  if (!gSpmi.up || gSpmi.repeaterApid < 0) {
    note("eUSB2 repeater: not read");
    return;
  }
  uint8_t st = 0, en = 0, fe = 0, fv = 0;
  const int a = gSpmi.repeaterApid;
  bool ok = spmiByte(a, kRepStatus, st) && spmiByte(a, kRepEnable, en) && spmiByte(a, kRepForceEn5, fe) && spmiByte(a, kRepForceVal5, fv);
  for (const auto &setting : baldurusb::repeater) {
    uint8_t value;
    if (!spmiByte(a, setting.reg, value)) { ok = false; break; }
    note("repeater tuning [%02x] = %02x (board %02x)", setting.reg, value, setting.value);
  }
  if (!ok) {
    note("eUSB2 repeater: a read failed");
    return;
  }
  note("eUSB2 repeater status %02x enable %02x force_en_5 %02x force_val_5 %02x (%s)",
       st, en, fe, fv, ((fe & kRepForce19p2) && (fv & kRepForce19p2)) ? "host: 19.2 MHz forced" : "device setting");
}

// One compact line: the summary property and the watch's comparison.
void summary(const TypecView &v, bool typecOk, const Clocks &c, const Core &k, const Qmp &q, const RoleDecision &r,
             char *line, size_t size)
{
  const Orientation o = orientation(v, q);
  char tc[96];
  if (!typecOk) snprintf(tc, sizeof tc, "typec unread");
  else if (!v.attached) snprintf(tc, sizeof tc, "typec detached vbus %u", v.vbus);
  else
    snprintf(tc, sizeof tc, "typec cc%u %s %s vbus %u", v.cc, v.sourceMode ? "source" : "sink",
             v.partner == Partner::source ? "rp" : v.partner == Partner::usbDevice ? "rd" : v.partner == Partner::audio ? "audio" : "other",
             v.vbus);
  snprintf(line, size, "%s | core %s%s%s | phy %s%s | orientation %s%s | role %s", tc,
           c.coreOn ? "on " : "off", c.coreOn && k.read ? prtcapName(prtcap(k.gctl)) : "",
           c.coreOn && k.read ? (vbusOverride(k) == 3 ? " override" : "") : "", c.phyOn ? "on " : "off",
           q.read ? qmpModeName(q.phyMode) : "", o.known ? orientationName(o.pmic ? o.pmic : o.gpio ? o.gpio : o.qmp) : "-",
           o.known && !o.agree ? " (witnesses DISAGREE)" : "", roleName(r.role));
}

// ---------------------------------------------------------------------------------------------- levels 5 and 6: the hardware
// The DMA region of our own xHCI probe: physically contiguous, 64 KiB aligned, below 4 GiB when possible (then every high half is
// 0 and the 64-bit write order cannot matter), else below 2^36. The core reaches it without cache coherence (a bypass bank): the
// CPU uses a second, write-combined (Normal non-cacheable) mapping only, after the cacheable alias is cleaned out of the caches
// (Sm8750Dwc3's and Sm8750Wifi's pattern). Kept for the life of the kernel once the controller has seen it.
struct Dma {
  IOBufferMemoryDescriptor *buffer;
  IOMemoryMap *map;
  uint8_t *va;
  uint64_t bus;
  uint32_t bytes;
  bool below4g;
};
Dma gDma;
smmudram::Map gDram;   // what Sm8750Dwc3's stage-1 table for stream 0x40 maps (DramStage1.h): the memory XNU manages

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

bool dmaAlloc(uint32_t bytes)
{
  if (gDma.va) return gDma.bytes >= bytes && (gArgs.smmu != 2 || gDram.covers(gDma.bus, gDma.bytes));
  const uint64_t masks[2] = {0x00000000ffff0000ull, 0x0000000fffff0000ull};
  for (unsigned i = 0; i < 2 && !gDma.va; ++i) {
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, masks[i]);
    if (!b) continue;
    if (b->prepare() != kIOReturnSuccess) {
      b->release();
      continue;
    }
    IOByteCount contiguous = 0;
    const uint64_t pa = b->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    uint8_t *cached = static_cast<uint8_t *>(b->getBytesNoCopy());
    if (!pa || (pa & (kRegionAlign - 1)) || contiguous < bytes || !cached || (gArgs.smmu == 2 && !gDram.covers(pa, bytes))) {
      b->complete();
      b->release();
      continue;
    }
    bzero(cached, bytes);
    cleanToPoc(cached, bytes);
    IOMemoryMap *m = b->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!m) {
      b->complete();
      b->release();
      continue;
    }
    gDma = {b, m, reinterpret_cast<uint8_t *>(m->getVirtualAddress()), pa, bytes, i == 0};
  }
  return gDma.va != nullptr;
}

// XhciHost.h's Hal: MMIO through the on-demand pages (load/store), the DMA region through its write-combined mapping.
struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  // The USB30 GDSC and the four branch clocks of the core and its glue, re-read now (the QSCRATCH store gate, K:7dffd78b342d).
  bool glueClocked()
  {
    using namespace sm8750hw;
    const BoardHw bh = hw(gArgs.baldur != 0);
    return gdscOn(load(kGcc + kGccUsb30Gdsc)) && branchOn(load(kGcc + kGccUsb30Master)) && branchOn(load(kGcc + kGccUsb30Sleep)) &&
           branchOn(load(kGcc + bh.gccCfgNocUsb3Axi)) && branchOn(load(kGcc + bh.gccAggreUsb3Axi));
  }
  uint32_t memRd(uint32_t off) { return off + 4 <= gDma.bytes ? rd32(uintptr_t(gDma.va) + off) : 0; }
  void memWr(uint32_t off, uint32_t v)
  {
    if (off + 4 <= gDma.bytes) wr32(uintptr_t(gDma.va) + off, v);
  }
  void memBarrier() { dsb(); }
  uint64_t dmaBus() const { return gDma.bus; }
};
KernelHal gHal;

// The SMMU stream 0x40: 1 a bypass bank (Sm8750Dwc3's SmmuStream.h: fine for our non-cacheable rings), 2 the identity-mapped stage 1
// bank, write-back (SmmuIdentity.h: coherent, for Apple's xHCI), which only Sm8750Dwc3 sets up (sm8750-usb=2): here it is borrowed.
// In start(), on the matching thread, as Sm8750Dwc3 does (the stream-match registers are not touched later from another thread).
Region gSmmu;
IOBufferMemoryDescriptor *gBaldurIdentityTable;
uint64_t gBaldurIdentityPa;
IdentityPlan gBaldurIdentityPlan;
IdentityTxn gBaldurIdentityTx;
uint32_t smmuRd(uint32_t off) { return rd32(gSmmu.va + off); }
void smmuWr(uint32_t off, uint32_t v)
{
  wr32(gSmmu.va + off, v);
  dsb();
}
void baldurIdentityAudit(uint32_t off, uint32_t want, uint32_t got, uint32_t mask)
{
  if (((want ^ got) & mask) != 0)
    note("baldur smmu audit mismatch off=%#x want=%08x got=%08x mask=%08x", off, want, got, mask);
}
// SM8850 baldur has two USB-C ports sharing one DWC3 controller:
//   TLMM gpio30 = 0 -> bottom port (USB 3.2 + DP, ucsi port0)
//   TLMM gpio30 = 1 -> side port   (USB 2.0 only, ucsi port1)
// The eUSB2 repeater on baldur is NXP PTN3222 on I2C5 @ 0x4f (already active from UEFI).
constexpr uint64_t kBaldurTlmmGpio30 = 0x0f100000ull + 30ull * 0x1000ull;
uint32_t gBaldurUsbPort = 0;       // 0 = bottom, 1 = side
BaldurUsbDwell gBaldurDwell;

void baldurSetUsbPort(uint32_t side)
{
  const uint32_t cfg = load(kBaldurTlmmGpio30);
  if (cfg != 0xffffffffu) {
    // Function 0 (GPIO), output enabled (bit 9), 2 mA drive, no pull
    store(kBaldurTlmmGpio30, (cfg & ~(0x3fu)) | (1u << 9));
    store(kBaldurTlmmGpio30 + 4u, side ? 2u : 0u);
    gBaldurUsbPort = side ? 1u : 0u;
    note("baldur usb-port: TLMM gpio30 -> %u (%s port)", gBaldurUsbPort, gBaldurUsbPort ? "side" : "bottom");
  }
}

void baldurSetupEusb2Repeater()
{
  const uint32_t g30Cfg = load(kBaldurTlmmGpio30);
  const uint32_t g30Io = load(kBaldurTlmmGpio30 + 4u);
  gBaldurUsbPort = (g30Io & 2u) ? 1u : 0u;

  // SM8850 (baldur-usb.dtsi): pmih010x@7 eusb2-repeater@fd00 on SPMI v8 bus 1 (PPID 0x7fd).
  // Arbiter v8 map: core=0x0c400000 (bus0_cnt=+0x04, bus1_cnt=+0x08), chnl_map=0x0c403000 (+4*apid, &0xfff),
  // spmi1 chnl_owner=0x0c43b000 (+4*(apid-bus0_cnt), &7), obsrvr=0x0c4c0000 (+0x20*apid), chnls=0x0c900000 (+0x200*apid).
  constexpr uint64_t kV8Core = 0x0c400000ull, kV8Map = 0x0c403000ull, kV8Bus1Owner = 0x0c43b000ull,
                     kV8Obsv = 0x0c4c0000ull, kV8Chnls = 0x0c900000ull;
  constexpr uint16_t kRptPpid = 0x7fdu;
  int rptApid = -1;
  uint32_t rptOwner = 0xffu;
  uint8_t st0 = 0xff, en0 = 0xff, fe0 = 0xff, fv0 = 0xff;
  uint8_t st1 = 0xff, en1 = 0xff, fe1 = 0xff, fv1 = 0xff;
  const char *spmiState = "no-apid";

  const uint32_t bus0Cnt = load(kV8Core + 0x04u) & 0x1fffu;
  const uint32_t bus1Cnt = load(kV8Core + 0x08u) & 0x1fffu;
  if (bus0Cnt > 0u && bus1Cnt > 0u && bus0Cnt + bus1Cnt <= 8192u) {
    IODeviceMemory *mMap = IODeviceMemory::withRange(kV8Map, 0x8000u);
    IOMemoryMap *mapMap = mMap ? mMap->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mMap) mMap->release();
    IODeviceMemory *mOwn = IODeviceMemory::withRange(kV8Bus1Owner, 0x8000u);
    IOMemoryMap *mapOwn = mOwn ? mOwn->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mOwn) mOwn->release();
    if (mapMap) {
      const uintptr_t mapVa = uintptr_t(mapMap->getVirtualAddress());
      const uintptr_t ownVa = mapOwn ? uintptr_t(mapOwn->getVirtualAddress()) : 0;
      for (uint32_t a = bus0Cnt; a < bus0Cnt + bus1Cnt; ++a) {
        const uint32_t entry = rd32(mapVa + 4u * a);
        if (!entry) continue;
        if ((entry & 0x1fffu) == kRptPpid) {
          const uint32_t own = ownVa ? (rd32(ownVa + 4u * (a - bus0Cnt)) & 7u) : 0xffu;
          if (rptApid < 0 || own == 0u) {
            rptApid = int(a);
            rptOwner = own;
            if (own == 0u) break;
          }
        }
      }
      mapMap->release();
    }
    if (mapOwn) mapOwn->release();
  }

  if (rptApid >= 0) {
    const uint32_t bus1Idx = uint32_t(rptApid) - bus0Cnt;
    if (rptOwner == 0xffu) rptOwner = load(kV8Bus1Owner + 4ull * bus1Idx) & 7u;
    const uint64_t obsvPa = kV8Obsv + 0x20ull * uint32_t(rptApid);
    const uint64_t chnlPa = kV8Chnls + 0x200ull * uint32_t(rptApid);
    const uint64_t obsvPage = obsvPa & ~0xfffull, chnlPage = chnlPa & ~0xfffull;
    IODeviceMemory *mO = IODeviceMemory::withRange(obsvPage, 0x1000u);
    IOMemoryMap *mapO = mO ? mO->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mO) mO->release();
    IODeviceMemory *mC = (rptOwner == 0u) ? IODeviceMemory::withRange(chnlPage, 0x1000u) : nullptr;
    IOMemoryMap *mapC = mC ? mC->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mC) mC->release();

    if (mapO) {
      const uintptr_t oVa = uintptr_t(mapO->getVirtualAddress()) + uintptr_t(obsvPa - obsvPage);
      auto v8Rd = [&](uintptr_t va, uint8_t reg, uint8_t *out, unsigned n) -> bool {
        return sm8750spmi::read(
                   [va](uint32_t off) { return rd32(va + off); },
                   [va](uint32_t off, uint32_t v) { wr32(va + off, v); dsb(); },
                   [](unsigned us) { IODelay(us); }, reg, out, n) == sm8750spmi::Result::ok;
      };
      uint8_t oType[2] = {};
      const bool obsvOk = v8Rd(oVa, 0x04u, oType, 2);
      (void)v8Rd(oVa, sm8750hw::kRepeaterStatus, &st0, 1);
      (void)v8Rd(oVa, sm8750hw::kRepeaterEnable, &en0, 1);
      (void)v8Rd(oVa, sm8750hw::kRptForceEn5, &fe0, 1);
      (void)v8Rd(oVa, sm8750hw::kRptForceVal5, &fv0, 1);
      spmiState = (rptOwner != 0u) ? "not-ee0" : "no-chnl";

      if (obsvOk && rptOwner == 0u && mapC) {
        const uintptr_t cVa = uintptr_t(mapC->getVirtualAddress()) + uintptr_t(chnlPa - chnlPage);
        uint8_t cType[2] = {};
        // XPU-safe gate: read-only ExtReadL on chnls+0x200*apid must match obsrvr+0x20*apid before any write.
        if (v8Rd(cVa, 0x04u, cType, 2) && cType[0] == oType[0] && cType[1] == oType[1]) {
          auto v8Wr = [&](uint8_t reg, uint8_t val) -> bool {
            return sm8750spmi::write(
                       [cVa](uint32_t off) { return rd32(cVa + off); },
                       [cVa](uint32_t off, uint32_t v) { wr32(cVa + off, v); if (off == sm8750spmi::kCmd) dsb(); },
                       [](unsigned us) { IODelay(us); }, reg, &val, 1) == sm8750spmi::Result::ok;
          };
          bool ok = true;
          // On baldur (SM8850), UEFI leaves pmih010x@0x7fd enabled (st=80 en=80 fe5=00 fv5=00) and hubs
          // attach at 480 Mbps cleanly; forcing PM8550B 19.2 MHz override regs (0xe8/0xed=0x40) broke
          // USB2 link detection on v0.2.1. Only turn EN_CTL1 on if found disabled.
          if ((en0 & sm8750hw::kRptEnable) == 0u) {
            ok = v8Wr(sm8750hw::kRepeaterEnable, sm8750hw::kRptEnable);
            IODelay(500);
          }
          (void)v8Rd(oVa, sm8750hw::kRepeaterStatus, &st1, 1);
          (void)v8Rd(oVa, sm8750hw::kRepeaterEnable, &en1, 1);
          (void)v8Rd(oVa, sm8750hw::kRptForceEn5, &fe1, 1);
          (void)v8Rd(oVa, sm8750hw::kRptForceVal5, &fv1, 1);
          spmiState = ok ? ((en0 & sm8750hw::kRptEnable) ? "kept-on" : "enabled") : "write-err";
        } else {
          spmiState = "chnl-verify-fail";
        }
      }
    }
    if (mapC) mapC->release();
    if (mapO) mapO->release();
  }

  char diag[280];
  snprintf(diag, sizeof diag,
           "pmih010x@0x7fd b0=%u b1=%u apid=%d ee=%u %s st=%02x->%02x en=%02x->%02x fe5=%02x->%02x fv5=%02x->%02x | gpio30=%08x/%08x (%s)",
           bus0Cnt, bus1Cnt, rptApid, rptOwner, spmiState, st0, st1, en0, en1, fe0, fe1, fv0, fv1,
           g30Cfg, g30Io, gBaldurUsbPort ? "side" : "bottom");
  if (gSelfService) gSelfService->setProperty("baldur-usbhost-repeater", diag);
  note("baldur repeater: %s", diag);
}

// SM8850 baldur pre-host PHY bring-up: enable SM8850 tcsr_usb2_clkref_en (0x01fd505c),
// switch pmih0108 eUSB2 repeater to host mode (19.2 MHz forced),
// initialize M31 eUSB2 HS PHY if powered down (COMMON0 bit 0 == 0, e.g. 0x48 on power-on boot),
// set HS_DISCONNECT_EN_TX (+0x1bc bit 4), and wake DWC3 UTMI+PIPE PHY interfaces BEFORE DCTL.CSFTRST.
void baldurPrepHostPhy()
{
  using namespace sm8750hw;
  // 0. Cold-boot guard: un-collapse SM8850 USB30_PRIM GDSC + 5 branch clocks + RCGs if ABL left
  //    the core powered off (fixes unplugged cold-boot OTG without requiring BaldurBootGui.efi).
  const Usb30ColdResult cold = ensureBaldurUsb30Power(gHal);
  if (cold.status != Usb30ColdStatus::alreadyOn) {
    note("baldur usb30 cold-boot: %s (gdsc %08x->%08x bcr=%u)",
         usb30ColdStatusName(cold.status), cold.gdscBefore, cold.gdscAfter, cold.pulsedBcr ? 1u : 0u);
  }
  baldurSetupEusb2Repeater();
  // 1. SM8850 TCSR USB2 refclk (tcsrcc-kaanapali.c: tcsr_usb2_clkref_en = 0x01fd505c, BIT(0))
  constexpr uint64_t kBaldurTcsrUsb2ClkRef = 0x01fd505cull;
  const uint32_t tcsr0 = load(kBaldurTcsrUsb2ClkRef);
  if (tcsr0 != 0xffffffffu && (tcsr0 & 1u) == 0u) {
    store(kBaldurTcsrUsb2ClkRef, tcsr0 | 1u);
    IODelay(100);
  }
  const uint32_t tcsr1 = load(kBaldurTcsrUsb2ClkRef);

  // 2. Snapshot M31 eUSB2 HS PHY @ 0x088e3000; if PHY_ENABLE (COMMON0 bit 0) is 0, run M31 init
  //    so M31 generates the UTMI clock required for DCTL.CSFTRST to clear.
  const uint32_t m3c = load(kM31 + kM31UtmiCtrl0) & 0xffu;
  const uint32_t m50 = load(kM31 + kM31Por) & 0xffu;
  const uint32_t m54 = load(kM31 + kM31Common0) & 0xffu;
  const uint32_t m64 = load(kM31 + kM31HsCtrl2) & 0xffu;
  const uint32_t m94 = load(kM31 + kM31Override) & 0xffu;
  bool ranM31Init = false;
  if (m54 != 0xffu && (m54 & 1u) == 0u) {
    ranM31Init = true;
    for (const RegWrite &w : kM31Init) {
      if (w.offset == kDelay) IODelay(w.value);
      else store(kM31 + w.offset, w.value);
    }
    IODelay(1000);
  }
  const uint64_t kM31Xcfgi = kM31 + 0x1bcu;
  const uint32_t m31Before = load(kM31Xcfgi);
  if (m31Before != 0xffffffffu) {
    store(kM31Xcfgi, m31Before | (1u << 4));
  }
  const uint32_t m31After = load(kM31Xcfgi);
  const uint32_t m54After = load(kM31 + kM31Common0) & 0xffu;

  // 3. Wake both DWC3 PHY interfaces BEFORE DCTL.CSFTRST (only when USB30 core is powered/clocked).
  uint32_t gctl0 = 0, u2_0 = 0, u3_0 = 0, qs0 = 0;
  if (cold.ready() && gHal.glueClocked()) {
    gctl0 = load(kDwc3 + kGctl);
    u2_0  = load(kDwc3 + kGusb2PhyCfg);
    u3_0  = load(kDwc3 + kGusb3PipeCtl);
    qs0   = load(kQscratch + kQsGeneralCfg);
    store(kDwc3 + kGctl, gctl0 | kGctlDsblClkGtng);
    store(kDwc3 + kGusb2PhyCfg, u2_0 & ~(kGusb2PhySusphy | kGusb2PhyEnblslpm));
    store(kDwc3 + kGusb3PipeCtl, u3_0 & ~(kGusb3PipeSusphy | (1u << 27)));
    IODelay(1000);
  }

  if (gSelfService) {
    const uint32_t g30Io = load(0x0f100000ull + 30ull * 0x1000ull + 4u);
    char diag[320];
    snprintf(diag, sizeof diag,
             "cold=%s tcsr=%x->%x m31=%02x/%02x/%02x->%02x/%02x/%02x(init=%u) 1bc=%02x->%02x g30=%x | GCTL=%08x U2=%08x U3=%08x QS=%08x | GDSC=%08x",
             usb30ColdStatusName(cold.status), tcsr0 & 0xffu, tcsr1 & 0xffu, m3c, m50, m54, m54After, m64, m94, ranM31Init ? 1u : 0u,
             m31Before & 0xffu, m31After & 0xffu, g30Io & 3u, gctl0, u2_0, u3_0, qs0, load(kGcc + kGccUsb30Gdsc));
    gSelfService->setProperty("baldur-usbhost-diag", diag);
  }
}
bool smmuSetup(uint32_t mode)
{
  using namespace sm8750hw;
  const uint64_t smmuBytes = hw(gArgs.baldur != 0).smmuBytes;
  if (!mapRegion(gSmmu, kSmmu, smmuBytes)) {
    note("smmu: the apps SMMU does not map: stream %#x left alone", kUsbStream);
    return false;
  }
  if (mode == 2 && gArgs.baldur) {
    // Quiesce UEFI DWC3 device mode if still running before programming SID 0x40 stage-1 bank.
    if (gdscOn(load(kGcc + kGccUsb30Gdsc))) {
      const uint32_t gctl = load(kDwc3 + kGctl);
      if (((gctl >> 12) & 3u) == 2u) {
        const uint32_t dctl = load(kDwc3 + kDctl);
        if (dctl & kDctlRunStop) {
          store(kDwc3 + kDctl, dctl & ~(kDctlRunStop | kDctlUlstChngReqMask));
          for (unsigned w = 0; w < 1000 && !(load(kDwc3 + kDsts) & kDstsDevCtrlHlt); ++w) IODelay(100);
        }
      }
    }
    smmudram::collectXnu(gDram);
    const unsigned pages = smmudram::buildTables(gDram, nullptr, 0, ~0u);
    if (!pages) {
      note("baldur smmu: no stage-1 tables for memory map (runs=%u overflow=%u)", gDram.count, gDram.overflow);
      return false;
    }
    const uint32_t bytes = pages * 4096u;
    gBaldurIdentityTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, 0x0000000ffffff000ull);
    if (!gBaldurIdentityTable || gBaldurIdentityTable->prepare() != kIOReturnSuccess) {
      note("baldur smmu: failed to allocate %u-byte stage-1 table", bytes);
      return false;
    }
    IOByteCount contiguous = 0;
    gBaldurIdentityPa = gBaldurIdentityTable->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    auto *table = static_cast<uint64_t *>(gBaldurIdentityTable->getBytesNoCopy());
    if (!table || contiguous < bytes || (gBaldurIdentityPa & 4095u) ||
        smmudram::buildTables(gDram, table, gBaldurIdentityPa, pages) != pages) {
      note("baldur smmu: stage-1 table build failed (pa=%#llx contig=%llu)", (unsigned long long)gBaldurIdentityPa,
           (unsigned long long)contiguous);
      return false;
    }
    cleanToPoc(table, bytes);
    Sm8750AppsSmmuGuard guard(0x55484231u);
    if (!guard.held) {
      note("baldur smmu: apps SMMU lock timeout");
      return false;
    }
    const uint64_t deadline = nowMs() + 100;
    const auto expired = [deadline] { return nowMs() >= deadline; };
    gBaldurIdentityPlan = planSmmuIdentity(kUsbStream, smmuBytes, smmuRd);
    if (gBaldurIdentityPlan.error) {
      note("baldur smmu: plan failed: %s (idr %08x/%08x/%08x scr0 %08x)", gBaldurIdentityPlan.error,
           gBaldurIdentityPlan.idr0, gBaldurIdentityPlan.idr1, gBaldurIdentityPlan.idr2, gBaldurIdentityPlan.scr0);
      return false;
    }
    const char *failure = applySmmuIdentity(gBaldurIdentityPlan, kUsbStream, gBaldurIdentityPa, smmuRd, smmuWr, expired,
                                            gBaldurIdentityTx, baldurIdentityAudit);
    if (failure) {
      note("baldur smmu: apply FAILED: %s (slot=%u bank=%u)", failure, gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank);
      (void)unwindSmmuIdentity(gBaldurIdentityPlan, smmuRd, smmuWr, expired, gBaldurIdentityTx);
      return false;
    }
    const uint32_t fsr = smmuRd(gBaldurIdentityPlan.cb() + kCbFsr);
    note("baldur smmu: SID %#x stage-1 WB READY slot=%u bank=%u ASID=%u table=%#llx pages=%u mapped-mib=%llu fsr=%08x",
         kUsbStream, gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank, gBaldurIdentityPlan.asid,
         (unsigned long long)gBaldurIdentityPa, pages, (unsigned long long)(gDram.bytes() >> 20), fsr);
    return true;
  }
  Sm8750AppsSmmuGuard guard(0x55484231u);
  if (!guard.held) return false;
  const uint64_t deadline = nowMs() + 100;
  const auto expired = [deadline] { return nowMs() >= deadline; };
  if (mode == 1) {
    const sm8750usb::SmmuPlan p = sm8750usb::planSmmuStream(kUsbStream, smmuBytes, smmuRd);
    const char *failure = sm8750usb::applySmmuStream(p, kUsbStream, smmuRd, smmuWr, expired);
    note("smmu: stream %#x: %s (groups %u banks %u; slot %u bank %u%s; smr %08x s2cr %08x)", kUsbStream,
         failure ? failure : p.keep ? "kept: it already bypasses" : "through a bypass bank (non-coherent: our rings are non-cacheable)",
         p.groups, p.banks, p.slot, p.bank, p.reuse ? ", the existing entry" : "", p.slot < 128 ? smmuRd(0x800 + 4 * p.slot) : 0,
         p.slot < 128 ? smmuRd(0xc00 + 4 * p.slot) : 0);
    return failure == nullptr;
  }
  note("smmu: stream %#x: the stage-1 domain is Sm8750Dwc3's (sm8750-usb=2): left alone", kUsbStream);
  return false;
}

// On wake from s2idle, verify that the SM8850 apps SMMU stage-1 WB context bank for SID 0x40
// is still intact; re-apply with our already-pinned page table if a deep sleep reset it.
bool baldurVerifyOrRestoreSmmu(bool *restored)
{
  if (restored) *restored = false;
  if (!gArgs.baldur || gArgs.smmu != 2 || !gSmmu.va || !gBaldurIdentityPa || !gBaldurIdentityTx.ready) return true;
  using namespace sm8750hw;
  Sm8750AppsSmmuGuard guard(0x55484232u);
  if (!guard.held) {
    note("baldur smmu wake: apps SMMU lock timeout");
    return false;
  }
  const auto noAudit = [](uint32_t, uint32_t, uint32_t, uint32_t) {};
  const bool cbOk = verifySmmuIdentity(gBaldurIdentityPlan, gBaldurIdentityPa, smmuRd, noAudit);
  const uint32_t smr = smmuRd(0x800u + 4u * gBaldurIdentityPlan.slot);
  const uint32_t s2cr = smmuRd(0xc00u + 4u * gBaldurIdentityPlan.slot);
  const bool routeOk = (smr == (0x80000000u | kUsbStream)) && ((s2cr & kS2crFields) == gBaldurIdentityPlan.bank);
  if (cbOk && routeOk) {
    note("baldur smmu wake: SID %#x stage-1 WB intact (slot=%u bank=%u fsr=%08x)", kUsbStream,
         gBaldurIdentityPlan.slot, gBaldurIdentityPlan.bank, smmuRd(gBaldurIdentityPlan.cb() + kCbFsr));
    return true;
  }
  note("baldur smmu wake: SID %#x stage-1 lost (cbOk=%u routeOk=%u smr=%08x s2cr=%08x); re-applying",
       kUsbStream, cbOk, routeOk, smr, s2cr);
  const uint64_t deadline = nowMs() + 100;
  const auto expired = [deadline] { return nowMs() >= deadline; };
  IdentityPlan p = planSmmuIdentity(kUsbStream, hw(gArgs.baldur != 0).smmuBytes, smmuRd);
  if (p.error) {
    note("baldur smmu wake: re-plan failed: %s", p.error);
    return false;
  }
  IdentityTxn tx;
  const char *failure = applySmmuIdentity(p, kUsbStream, gBaldurIdentityPa, smmuRd, smmuWr, expired, tx, baldurIdentityAudit);
  if (failure) {
    note("baldur smmu wake: re-apply FAILED: %s (slot=%u bank=%u)", failure, p.slot, p.bank);
    (void)unwindSmmuIdentity(p, smmuRd, smmuWr, expired, tx);
    return false;
  }
  gBaldurIdentityPlan = p;
  gBaldurIdentityTx = tx;
  if (restored) *restored = true;
  note("baldur smmu wake: SID %#x stage-1 WB restored slot=%u bank=%u fsr=%08x", kUsbStream, p.slot, p.bank,
       smmuRd(p.cb() + kCbFsr));
  return true;
}

// ------------------------------------------------------------------------------------------------- levels 5 and 6: the steps
HostPolicy policy()
{
  HostPolicy p;
  p.coreSoftReset = gArgs.csr;
  p.utmiAsPipe = gArgs.utmi != 0;
  return p;
}

bool hostSwitchLogged(SwitchResult &sw)
{
  if (!gHostDeadline || nowMs() >= gHostDeadline) {
    stage(-10, "host switch refused without a live deadline");
    return false;
  }
  stage(10, "host switch: the device controller stopped, the glue (override off, UTMI as PIPE), soft reset, PRTCAPDIR host");
  sw = hostSwitch(gHal, policy());
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: %s GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, UTMI as PIPE %u; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       ipName(sw.gsnpsid), sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & sm8750hw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & sm8750hw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & sm8750hw::kQsLane0PwrPresent) != 0),
       unsigned(utmiAsPipeBits(f.qsGeneral)), sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.guctl, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  note("host switch: as Linux's host: GCTL clock gating %s%s, GUCTL1 %08x (RESUME_OPMODE_HS_HOST %u), GUSB2PHYCFG SUSPHY %u ENBLSLPM %u",
       (n.gctl & kGctlDsblClkGtng) ? "off" : "ON", sw.clockGatingOff ? " (turned off here)" : "", n.guctl1,
       (n.guctl1 & kGuctl1ResumeOpmodeHsHost) != 0, (n.gusb2 & kGusb2PhySusphy) != 0, (n.gusb2 & kGusb2PhyEnblslpm) != 0);
  if (gSelfService) {
    char st[300];
    const uint32_t gsbus = load(sm8750hw::kDwc3 + kGsbusCfg0);
    const uint32_t gfladj = load(sm8750hw::kDwc3 + kGfladj);
    const uint32_t fsr = (gArgs.baldur && gSmmu.va && gBaldurIdentityTx.ready) ? smmuRd(gBaldurIdentityPlan.cb() + kCbFsr) : 0u;
    snprintf(st, sizeof st, "id=%08x/%08x GCTL=%08x GSTS=%08x U2=%08x U3=%08x GUCTL=%08x GUCTL1=%08x GFLADJ=%08x SBB0=%08x QS=%08x smmuFsr=%08x ok=%u",
             sw.gsnpsid, sw.gversion, n.gctl, n.gsts, n.gusb2, n.gusb3, n.guctl, n.guctl1, gfladj, gsbus, n.qsGeneral, fsr, sw.ok ? 1u : 0u);
    gSelfService->setProperty("baldur-usbhost-state", st);
  }
  if (!sw.ok) stage(-10, sw.why);
  return sw.ok;
}

struct Probe {
  Xhci x;
  Rings rings;
  bool running = false, noopOk = false;
};

// Our own xHCI probe up to a running controller and the No-Op command (stages 11..17). False: stopped at a stage (logged).
bool xhciProbe(Probe &pr)
{
  stage(11, "xHCI capabilities");
  pr.x = readCaps(gHal);
  const Clocks clks = surveyClocks(load, gArgs.baldur != 0);
  const Xhci live = surveyXhci(clks, surveyCore(clks, load), 1, load);   // the walk: protocols per port
  pr.x.protocolCount = live.protocolCount;
  for (unsigned i = 0; i < live.protocolCount; ++i) pr.x.protocols[i] = live.protocols[i];
  RingLayout l = ringLayout(pr.x, gArgs.slots);
  note("xHCI version %x.%02x, caplength %#x, %u slots (%u used), %u ports, %u scratchpad buffers, ERST max %u, AC64 %u CSZ %u PPC %u; "
       "doorbells %#x runtime %#x; protocols %u; region %#x bytes%s%s",
       pr.x.hciVersion >> 8, pr.x.hciVersion & 0xff, pr.x.capLength, pr.x.maxSlots, l.slots, pr.x.maxPorts, hcsScratchpads(pr.x.cap[2]),
       hcsErstMax(pr.x.cap[2]), pr.x.ac64, pr.x.csz, pr.x.ppc, pr.x.dbOff, pr.x.rtsOff, pr.x.protocolCount, l.bytes, l.error ? ": " : "",
       l.error ? l.error : "");
  if (l.error) {
    stage(-11, l.error);
    return false;
  }
  stage(12, "DMA region");
  if (!dmaAlloc(l.bytes)) {
    stage(-12, "no 64 KiB aligned contiguous DMA region");
    return false;
  }
  note("dma: %#x bytes at %#llx (%s), write-combined CPU mapping %p", gDma.bytes, (unsigned long long)gDma.bus,
       gDma.below4g ? "below 4 GiB: the 64-bit halves' order cannot matter" : "above 4 GiB: high halves first", gDma.va);
  pr.rings.l = l;
  pr.rings.bus = gDma.bus;
  stage(13, "xHCI halt and HCRST");
  const ResetResult rs = xhciReset(gHal, pr.x);
  note("xHCI reset: USBCMD %08x USBSTS %08x (was running %u; CNR %u us, halt %u us, HCRST + CNR %u us): %s", rs.usbcmd, rs.usbsts,
       rs.wasRunning, rs.cnrUs, rs.haltUs, rs.resetUs, rs.ok ? "ok" : rs.why);
  if (!rs.ok) {
    stage(-13, rs.why);
    return false;
  }
  stage(14, "xHCI rings: DCBAA, command ring, event ring, ERST, scratchpads");
  const InitResult in = xhciInit(gHal, pr.x, pr.rings);
  note("xHCI rings: DCBAAP %#llx CRCR %#llx ERSTBA %#llx ERDP %#llx CONFIG %08x PAGESIZE %08x USBSTS %08x: %s",
       (unsigned long long)in.dcbaap, (unsigned long long)in.crcr, (unsigned long long)in.erstba, (unsigned long long)in.erdp, in.config,
       in.pageSize, in.usbsts, in.ok ? "read back" : in.why);
  if (!in.ok) {
    stage(-14, in.why);
    return false;
  }
  stage(15, "root port power");
  const PortsResult ports = portsUp(gHal, pr.x);
  note("ports: %u, %u switched on (PPC %u)", ports.count, ports.powered, pr.x.ppc);
  stage(16, "run (RS 1, polled: no interrupt enabled)");
  const RunResult run = xhciRun(gHal, pr.x);
  note("xHCI run: USBCMD %08x USBSTS %08x after %u us: %s", run.usbcmd, run.usbsts, run.waitedUs, run.ok ? "running" : run.why);
  if (!run.ok) {
    stage(-16, run.why);
    return false;
  }
  pr.running = true;
  stage(17, "No-Op command");
  const NoopResult n = noop(gHal, pr.x, pr.rings);
  note("No-Op: event %08x %08x %08x %08x: type %u code %u for TRB %#llx (expected %#llx) after %u us, %u other events (ports %#x), "
       "USBSTS %08x: %s",
       n.completion.d[0], n.completion.d[1], n.completion.d[2], n.completion.d[3], n.completion.type(), n.completion.code(),
       (unsigned long long)n.completion.pointer(), (unsigned long long)n.trb, n.waitedUs, n.other, n.portEvents, n.usbsts,
       n.ok ? "PASS" : n.why);
  if (!n.ok) stage(-17, n.why);
  pr.noopOk = n.ok;
  return n.ok;
}

// The supported protocols as the switch left the controller (loads only), kept in x for the port lines, each with its dword 2: for
// USB 2, what the controller offers for link power management (HLC, BLC). Linux turns hardware LPM off on this controller
// (snps,usb2-lpm-disable); Apple's xHCI decides by itself, and the watch's PORTPMSC shows what it chose (HLE, L1S).
void protocolLines(Xhci &x)
{
  const Clocks clks = surveyClocks(load, gArgs.baldur != 0);
  const Xhci walk = surveyXhci(clks, surveyCore(clks, load), 1, load);
  x.protocolCount = walk.protocolCount;
  for (unsigned i = 0; i < walk.protocolCount; ++i) x.protocols[i] = walk.protocols[i];
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    char lpm[96] = "";
    if (p.major == 2)
      snprintf(lpm, sizeof lpm, "; USB 2 LPM: HLC %u BLC %u (Linux: hardware LPM off)", (p.ports & kProtoHlc) != 0,
               (p.ports & kProtoBlc) != 0);
    note("xHCI protocol USB %x.%02x ports %u..%u: dword 2 %08x%s", p.major, p.minor, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset, p.ports, lpm);
  }
  if (!walk.walked) note("xHCI protocols: not walked (%s)", walk.why);
}

void portLine(const Xhci &x, unsigned port, uint32_t v, const char *what)
{
  note("port %u (USB %u)%s%s PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s, changes %03x",
       port, portMajor(x, port), *what ? " " : "", what, v, (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0,
       (v & kPortOca) != 0, portLinkState(v), speedName(portSpeed(v)), (v & kPortChangeBits) >> 17);
}

// The root ports: each one's state; a connected USB 2 port reset (sm8750-usbhost-reset=1); the change bits acknowledged.
void portsReport(Probe &pr, char *summaryOut, size_t size)
{
  stage(18, "root ports: connection (and, with sm8750-usbhost-reset=1, a USB 2 port reset)");
  size_t used = 0;
  summaryOut[0] = 0;
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(pr.x, i));
    portLine(pr.x, i, v, "");
    const char *state = (v & kPortCcs) ? "connected" : "-";
    if ((v & kPortCcs) && gArgs.reset && portMajor(pr.x, i) == 2) {
      const PortResetResult r = portReset(gHal, pr.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "", r.ok ? " speed" : "");
      state = r.ok ? speedName(portSpeed(r.after)) : "reset failed";
    } else {
      portAck(gHal, pr.x, i, v);
    }
    if (used < size) used += size_t(snprintf(summaryOut + used, size - used, "%s%u:%s", i > 1 ? " " : "", i, state));
  }
  uint32_t ports = 0;
  const unsigned events = drainEvents(gHal, pr.x, pr.rings, &ports);
  if (events) note("events: %u more (port status changes for ports %#x), acknowledged", events, ports);
}

// The host session's watch: PORTSC re-read every period, a line per change; events drained.
void portWatch(Probe &pr, uint32_t seconds)
{
  if (!seconds) return;
  stage(19, "port watch (plug and unplug now)");
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  uint32_t last[16] = {};
  for (unsigned i = 1; i <= count; ++i) last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
  const uint64_t start = nowMs(), end = gHostDeadline ? gHostDeadline : start + uint64_t(seconds) * 1000;
  unsigned changes = 0;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    uint32_t ports = 0;
    drainEvents(gHal, pr.x, pr.rings, &ports);
    for (unsigned i = 1; i <= count; ++i) {
      const uint32_t v = gHal.rd(portscAt(pr.x, i));
      if ((v & ~kPortChangeBits) == last[i - 1] && !(v & kPortChangeBits)) continue;
      const uint64_t at = nowMs() - start;
      char what[32];
      snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
      if ((v & ~kPortChangeBits) != last[i - 1]) {
        ++changes;
        portLine(pr.x, i, v, what);
      }
      last[i - 1] = v & ~kPortChangeBits;
      if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(pr.x, i) == 2) {
        const PortResetResult r = portReset(gHal, pr.x, i);
        note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
             r.ok ? speedName(portSpeed(r.after)) : "");
        last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
      } else {
        portAck(gHal, pr.x, i, v);
      }
    }
  }
  note("port watch done: %u changes in %u s; USBSTS %08x", changes, seconds, gHal.rd(xhciAt(pr.x).op + kOpUsbSts));
}

// The end of a host session: the controller halted and reset (it forgets the rings); with sm8750-usbhost-back, device mode.
bool hostEnd(Probe *pr, const SwitchResult &sw, bool back)
{
  // A failed RUN acknowledgement can still leave RS=1. Stop every probed
  // controller, including partial starts, before changing role.
  if (pr && pr->x.sane) {
    const StopResult st = xhciStop(gHal, pr->x);
    note("xHCI stop: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
    if (!st.ok) { stage(-20, "xHCI stop unconfirmed: device reclaim forbidden"); return false; }
    pr->running = false;
  }
  if (!back) {
    note("host mode kept (sm8750-usbhost-back=0): the core stays in the host role until the next boot");
    return true;
  }
  stage(20, "back to device mode (sm8750-usbhost-back)");
  const BackResult b = backToDevice(gHal, sw, policy());
  note("back: GCTL %08x (PRTCAPDIR %u) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, prtcap(b.now.gctl), b.now.gusb2, b.now.gusb3, b.now.guctl, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (Sm8750Dwc3's takeover programs the rest)" : b.why);
  note("back: GUCTL1 %08x (found %08x), GCTL clock gating %s (found %s)", b.now.guctl1, sw.found.guctl1,
       (b.now.gctl & kGctlDsblClkGtng) ? "off" : "on", (sw.found.gctl & kGctlDsblClkGtng) ? "off" : "on");
  if (!b.ok) stage(-20, b.why);
  return b.ok;
}

}  // namespace

// --------------------------------------------------------------------------------------------- level 6: Sm8750UsbHostNub (A1)
// The provider Apple's AppleUSBXHCI gets instead of a PCI device, after QcomDwc3's QcomDwc3Nub (BSD-2-Clause-Patent; facts and
// shape, written anew): the core's first 32 KiB as device memory 0, the name usb-host0, a 4-byte bus-number 0, and interrupt
// source 0 in the IOService terms an IOInterruptEventSource uses (type, register, enable, disable). The line is SPI 133 through
// ArmCpu's armcpu_spi_attach (Sm8750Irq.h's SpiLine: one handler per INTID, no detach): enable/disable are the distributor's
// set-enable / clear-enable bits (write-one, no read-modify-write). With sm8750-usbhost-irq=0, when the line is taken (Sm8750Dwc3's
// sm8750-usb-irq=1), or after a storm (20000 entries in 100 ms: the line off for good), a thread calls the handler every millisecond
// while the source is enabled, with interrupts off as a primary handler would run, and is parked otherwise. The source itself
// (register, unregister, enable, disable, the deliveries in flight) is NubInterrupt.h.
class Sm8750UsbHostNub : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
};
OSDefineMetaClassAndStructors(Sm8750UsbHostNub, IOService)

namespace {

constexpr const char *kStackGate = "Sm8750UsbHostStack";   // the IOResources gate of the stack's resource personalities
constexpr int kNubSources = 3;   // source 0: SPI 133 (level); sources 1..2: xHCI interrupters 1 (I/O) & 2 (isoch)
// Adapted from xqy272-AsterPad 07-usb-drain.patch (BSD-2-Clause-Patent).
using NubSecSrc = sm8750usbhost::NubSource<IOInterruptAction, OSObject, IOService>;
struct NubIrq {
  sm8750usbhost::NubSource<IOInterruptAction, OSObject, IOService> src;
  NubSecSrc sec[kNubSources - 1];
  volatile uint32_t secServing;
  volatile bool polled, pollThread, lineTried;
  sm8750irq::SpiLine line;
  sm8750irq::StormGuard storm;
  sm8750irq::Waiter pollWake;
  volatile uint64_t entries, strays, polls, secCalls, secPolls, missed0;
  volatile uint64_t secRegs;
  IOMemoryMap *rtMap;
  volatile uint8_t *rtVa;
  volatile uint8_t *portVa;   // the first root port's PORTSC
  uint32_t portCount;
  thread_call_t secPollCall;
  uint64_t seenEntries, busyUntil, holdAbs;
  volatile bool secPollActive;
  unsigned logged;   // registrations logged (the first few of a boot)
};
NubIrq gNubIrq;

void ensureRtMap()
{
  NubIrq &q = gNubIrq;
  if (q.rtVa) return;
  if (!q.rtMap) {
    if (IODeviceMemory *m = IODeviceMemory::withRange(kXhci, kXhciBytes)) {
      q.rtMap = m->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
      m->release();
    }
  }
  if (q.rtMap && q.rtMap->getVirtualAddress()) {
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(q.rtMap->getVirtualAddress());
    const uint32_t rts = rd32(uintptr_t(base) + 0x18u) & ~0x1fu;
    if (rts != 0u && rts + 0x80u <= kXhciBytes) q.rtVa = base + rts;
    const uint32_t ports = rd32(uintptr_t(base) + 0x4u) >> 24;                      // HCSPARAMS1 MaxPorts
    const uint32_t first = (rd32(uintptr_t(base)) & 0xffu) + 0x400u;                // CAPLENGTH + the port register sets
    if (ports && ports <= 8u && first + ports * 0x10u <= kXhciBytes) {
      q.portVa = base + first;
      q.portCount = ports;
    }
  }
}

// A device on any root port (PORTSC CCS). Unknown counts as one: the poll then stays as fast as it was.
bool rootPortConnected()
{
  const NubIrq &q = gNubIrq;
  if (!q.portVa) return true;
  for (uint32_t i = 0; i < q.portCount; ++i)
    if (rd32(uintptr_t(q.portVa) + i * 0x10u) & 1u) return true;
  return false;
}

void nubDeliverSecondary()
{
  NubIrq &q = gNubIrq;
  if (__atomic_exchange_n(&q.secServing, 1u, __ATOMIC_ACQUIRE)) return;
  for (int i = 0; i < kNubSources - 1; ++i) {
    if (q.sec[i].deliver(i + 1)) sm8750irq::bump(q.secCalls);
  }
  __atomic_store_n(&q.secServing, 0u, __ATOMIC_RELEASE);
}

void armSecPollMs(uint32_t ms)
{
  NubIrq &q = gNubIrq;
  if (!q.secPollCall || !__atomic_load_n(&q.secPollActive, __ATOMIC_ACQUIRE)) return;
  uint64_t deadline = 0;
  clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
  thread_call_enter_delayed(q.secPollCall, deadline);
}

void nubSecPoll(thread_call_param_t, thread_call_param_t)
{
  NubIrq &q = gNubIrq;
  if (!__atomic_load_n(&q.secPollActive, __ATOMIC_ACQUIRE)) return;
  const bool hasSec = q.sec[0].registered() || q.sec[1].registered();
  if (!hasSec && !gArgs.baldur) return;
  sm8750irq::bump(q.secPolls);
  const uint64_t curEntries = q.entries;
  bool busy = (curEntries != q.seenEntries);
  q.seenEntries = curEntries;
  bool iman0Pending = false;
  if (q.rtVa) {
    const uint32_t iman0 = rd32(uintptr_t(q.rtVa) + 0x20u);
    const uint32_t iman1 = rd32(uintptr_t(q.rtVa) + 0x40u);
    const uint32_t iman2 = rd32(uintptr_t(q.rtVa) + 0x60u);
    // Adapted from xqy272-AsterPad 09-usb-idle.patch (BSD-2-Clause-Patent):
    // A serviced primary IRQ alone need not extend the 250 ms burst when both sockets remain empty.
    // Still deliver this poll, and never cut short startup or an existing busy deadline.
    // Opt-out: baldur-usb-idle-opt=0.
    if (busy && q.portVa && q.portCount == 2u &&
        baldurUsbEmptyIrq(gArgs.baldur != 0, q.line.up, q.polled, q.portCount,
                          rd32(uintptr_t(q.portVa)), rd32(uintptr_t(q.portVa) + 0x10u),
                          iman0, iman1, iman2, gArgs.usbIdleOpt != 0))
      busy = false;
    if ((iman1 | iman2) & 1u) busy = true;
    if ((iman0 & 1u) != 0u && q.src.live()) {
      iman0Pending = true;
      busy = true;
    }
  }
  const boolean_t was = ml_set_interrupts_enabled(FALSE);
  if (iman0Pending) {
    if (q.src.deliver()) sm8750irq::bump(q.missed0);
  }
  if (hasSec) nubDeliverSecondary();
  ml_set_interrupts_enabled(was);
  const uint64_t now = mach_absolute_time();
  if (busy) q.busyUntil = now + q.holdAbs;
  // With nothing plugged in there is no transfer to complete; relax disconnected idle polling from 100 ms to 250 ms
  // when no secondary action is registered. A plug raises interrupt 0, which makes the next poll busy.
  armSecPollMs((now < q.busyUntil) ? 4u : rootPortConnected() ? 20u : hasSec ? 100u : 250u);
}

void startSecPoll()
{
  NubIrq &q = gNubIrq;
  ensureRtMap();
  if (!q.holdAbs) nanoseconds_to_absolutetime(250ull * 1000000ull, &q.holdAbs);
  if (!q.secPollCall) q.secPollCall = thread_call_allocate(nubSecPoll, nullptr);
  if (q.secPollCall) {
    q.busyUntil = mach_absolute_time() + q.holdAbs;
    __atomic_store_n(&q.secPollActive, true, __ATOMIC_RELEASE);
    armSecPollMs(4u);
  }
}

void lineMask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd) {
    wr32(q.line.gicd + sm8750irq::gicdIcenabler(q.line.id), sm8750irq::gicdBit(q.line.id));
    dsb();
  }
}
void lineUnmask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd && !q.line.tripped) {
    wr32(q.line.gicd + 0x100 + 4 * (q.line.id / 32), sm8750irq::gicdBit(q.line.id));   // GICD_ISENABLER
    dsb();
  }
}
void nubSleep(unsigned ms) { IOSleep(ms); }
// Delivery off, the line masked, nothing in flight; endSession closes the session as well (enables are refused until appleUp opens
// the next one). Apple's own unregisterInterrupt never closes it: its work loop registers source 0 again within the same session.
bool nubQuiesce(bool endSession)
{
  NubIrq &q = gNubIrq;
  lineMask();
  if (endSession) {
    __atomic_store_n(&q.secPollActive, false, __ATOMIC_RELEASE);
    if (q.secPollCall) {
      thread_call_cancel_wait(q.secPollCall);
      thread_call_cancel_wait(q.secPollCall);
    }
    // A SPI handler can still be returning from source 0. Close each
    // secondary source before permitting release of this session's nub.
    (void)q.src.close(nubSleep, 0);
    for (int i = 0; i < kNubSources - 1; ++i) (void)q.sec[i].close(nubSleep, 0);
    for (unsigned elapsed = 0; ; ++elapsed) {
      bool drained = q.src.quiesce(nubSleep, 0);
      for (int i = 0; i < kNubSources - 1; ++i)
        if (!q.sec[i].quiesce(nubSleep, 0)) drained = false;
      if (drained || elapsed == 1000) return drained;
      nubSleep(1);
    }
  }
  return q.src.quiesce(nubSleep, 1000);
}

// Primary interrupt context (ArmCpu's handler, before the EOI): Apple's filter runs here and disables the source until its work
// loop has run (IOFilterInterruptEventSource's disableInterruptOccurred calls disableInterrupt below).
void nubPrimary(void *)
{
  NubIrq &q = gNubIrq;
  sm8750irq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    // A line that does not stop: off at the distributor for good (on every entry, in case an enable re-enabled it while the guard
    // tripped), and the poll thread takes the source over.
    const bool first = !q.line.tripped;
    q.line.disable();
    if (first) {
      q.polled = true;
      q.pollWake.kick();
    }
    return;
  }
  if (!q.src.deliver()) {
    sm8750irq::bump(q.strays);
    lineMask();
  } else {
    nubDeliverSecondary();
  }
}
void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost-poll");
  NubIrq &q = gNubIrq;
  for (;;) {
    const uint32_t seen = q.pollWake.now();
    if (!q.polled || !q.src.live()) {   // parked until an enable (or the storm fallback) kicks it
      q.pollWake.wait(seen, 60000);
      continue;
    }
    IOSleep(1);
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    const bool ran = q.src.deliver();
    ml_set_interrupts_enabled(was);
    if (ran) sm8750irq::bump(q.polls);
  }
}
void startPollThread()
{
  NubIrq &q = gNubIrq;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  } else {
    note("nub: no poll thread: a polled source would never be delivered");
  }
}
const char *nubPath()
{
  const NubIrq &q = gNubIrq;
  return !q.polled ? "SPI 133" : q.line.tripped ? "polled (SPI 133 stormed)" : gArgs.irq ? "polled (SPI 133 taken)" : "polled (sm8750-usbhost-irq=0)";
}

}  // namespace

IOReturn Sm8750UsbHostNub::getInterruptType(int source, int *interruptType)
{
  if (source < 0 || source >= kNubSources || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = (source == 0) ? kIOInterruptTypeLevel : kIOInterruptTypeEdge;
  return kIOReturnSuccess;
}

// IOInterruptController's rule: a source starts disabled; enableInterrupt delivers. Called at every IOInterruptEventSource creation
// and every time one is added to a work loop again.
IOReturn Sm8750UsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources || !handler) return kIOReturnNoInterrupt;
  if (source != 0) {
    NubSecSrc &s = q.sec[source - 1];
    if (!s.install(target, handler, refCon, this)) return kIOReturnNoResources;
    sm8750irq::bump(q.secRegs);
    startSecPoll();
    if (q.logged < 12) {
      q.logged++;
      note("nub: interrupt %d registered (edge, secondary poll 4/20 ms) by %s", source,
           target ? target->getMetaClass()->getClassName() : "?");
    }
    return kIOReturnSuccess;
  }
  if (q.src.registered()) return kIOReturnNoResources;
  if (gArgs.irq && !q.lineTried) {
    // The first registration of the boot takes the line unless Sm8750Dwc3 has it (sm8750-usb-irq=1). There is no detach: the line
    // stays ours, masked whenever the source is not enabled.
    q.lineTried = true;
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = sm8750irq::stormGuard(window, 20000);
    const IOReturn r = q.line.attach(sm8750irq::intid(sm8750hw::kDwc3Spi), false, nubPrimary, nullptr);
    if (r == kIOReturnSuccess)
      note("nub: SPI %u (INTID %u, level) attached, readback %#x router %#llx; masked until enabled", sm8750hw::kDwc3Spi, q.line.id,
           q.line.readback, (unsigned long long)q.line.router);
    else
      note("nub: SPI %u not attached (%#x: taken by Sm8750Dwc3's sm8750-usb-irq=1?): polled every 1 ms", sm8750hw::kDwc3Spi, r);
  }
  lineMask();   // registered disabled: until enableInterrupt
  q.polled = !q.line.live();
  startPollThread();
  if (!q.src.install(target, handler, refCon, this)) return kIOReturnNoResources;
  if (gArgs.baldur) startSecPoll();
  if (q.logged < 12) {
    q.logged++;
    note("nub: interrupt 0 registered (%llu, %llu unregistered) by %s: %s", (unsigned long long)q.src.registers,
         (unsigned long long)q.src.unregisters, target ? target->getMetaClass()->getClassName() : "?", nubPath());
  }
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    NubSecSrc &s = q.sec[source - 1];
    return s.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
  }
  if (q.src.foreign(this)) return kIOReturnSuccess;   // an earlier session's event source, freed late
  lineMask();
  return q.src.remove(this, nubSleep, 1000) ? kIOReturnSuccess : kIOReturnBusy;
}

IOReturn Sm8750UsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    NubSecSrc &s = q.sec[source - 1];
    return s.enable(this) ? kIOReturnSuccess : s.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  }
  if (!q.src.enable(this)) return q.src.registered() ? kIOReturnNotReady : kIOReturnNoInterrupt;
  if (q.polled) q.pollWake.kick();
  else lineUnmask();
  return kIOReturnSuccess;
}

IOReturn Sm8750UsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source < 0 || source >= kNubSources) return kIOReturnNoInterrupt;
  if (source != 0) {
    q.sec[source - 1].disable(this);
    return kIOReturnSuccess;
  }
  if (q.src.foreign(this)) return kIOReturnSuccess;
  q.src.disable(this);
  lineMask();
  return kIOReturnSuccess;
}

namespace {

Sm8750UsbHostNub *gNub;
IOService *gAppleXhci;   // retained once seen

// The nub, attached to the platform expert as QcomDwc3 does (the provider chain Apple's family sees above a PCI controller ends
// at the platform too). Not registered yet.
Sm8750UsbHostNub *makeNub()
{
  Sm8750UsbHostNub *nub = OSTypeAlloc(Sm8750UsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  bool ok = nub && nub->init() && ranges && zero;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    nub->setProperty("sm8750-usbhost-nub", "DWC3 usb@a600000 xHCI window, SPI 133 (docs/drivers/usb-host.md H6)");
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

// What Apple's stack enumerated: how many IOUSBHostDevice services, the last one's vendor and product (QcomDwc3's hostStats).
unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

// ---- the hand-off's trace across a reset (HostTrace.h): PMIC SDAM2, the PMIC's PON log, the next boot's report
constexpr const char *kPanicAction = "IOPlatformPanicAction", *kHaltRestartAction = "IOPlatformHaltRestartAction";
struct TraceStore {
  bool panicking = false;   // set by the panic action: from then on a write never waits on the SPMI lock past 2 ms
  void operator()(unsigned off, uint8_t v) const
  {
    const uint8_t reg = uint8_t(baldurusb::traceSdamOffset + off);
    if (__atomic_load_n(&panicking, __ATOMIC_ACQUIRE)) (void)sm8750_sdam_write8_now(baldurusb::traceSdamPpid, reg, v);
    else (void)sm8750_sdam_write8(baldurusb::traceSdamPpid, reg, v);
  }
};
trace::Writer<TraceStore> gTrace;
const char *gLoanEndReason = "none";   // the last loan's END reason (loanEndName)
uint8_t gPonPos = 0xff;   // the PON log's push position at this boot's start
thread_call_t gTraceTick;
uint64_t gTraceFastUntil;   // root ports sampled every 20 ms until a device enumerated or this time

void traceArm()
{
  uint64_t deadline = 0;
  clock_interval_to_deadline(trace::kTickMs, kMillisecondScale, &deadline);
  thread_call_enter_delayed(gTraceTick, deadline);
}
// The time byte every 500 ms while the hand-off runs, from a thread call: it keeps counting while the loan's thread is stuck.
void traceTick(thread_call_param_t, thread_call_param_t)
{
  const uint64_t now = nowMs();
  gTrace.tick(now);
  if (gTrace.running() && (gTrace.step & trace::kStepMask) < trace::kDevice && now - gTrace.beginMs < 25500) traceArm();
}
void traceBegin(int vbus, bool diagnostic)
{
  gTrace.begin(nowMs(), vbus, diagnostic, gPonPos);
  gLoanEndReason = "none";
  gTraceFastUntil = 0;
  if (gTraceTick) traceArm();
}
void traceStep(trace::Step s) { gTrace.advance(s, nowMs()); }
// The loan just ended: its steps with their times, the END reason and how it came back, in the registry, where a reader finds
// them after the return (the log has lost the loan's first lines by then).
void publishLoan(IOService *self, const char *result)
{
  char line[3 * trace::kLineMax];
  const size_t n = trace::loanLine(line, sizeof line, gTrace);
  snprintf(line + n, sizeof line - n, "; END %s; RETURN %s", gLoanEndReason, result);
  self->setProperty("sm8750-usbhost-last-loan", line);
}
// What Apple's driver does with the attached device, from our side: the root ports' state and the enumerated devices (reads only).
void traceSample(const Xhci &x)
{
  using namespace trace;
  const uint64_t now = nowMs();
  for (unsigned i = 1; i <= x.maxPorts && i <= 16; ++i) {
    const uint32_t v = gHal.rd(portscAt(x, i));
    if (v & kPortCcs) gTrace.advance((v & kPortPr) ? kPortReset : (v & kPortPed) ? kPortEnabled : kPortConnect, now);
  }
  uint32_t vidPid = 0;
  if ((gTrace.step & kStepMask) >= kPortEnabled && usbDevices(&vidPid)) gTrace.advance(kDevice, now);
}

// The PON log's push position now and the first bytes pushed after the previous boot's loan began, which begin with the reset that
// ended it (read only, SPMI observer).
void ponRead(trace::Previous &p, uint8_t *pushed, unsigned capacity)
{
  using namespace sm8750power;
  using namespace trace;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return;
  const Arbiter a = spmiArbiter(gIo);
  int apid[kPonMaxBlocks] = {-1, -1};
  unsigned mapped = 0;
  while (a.v7 && mapped < kPonMaxBlocks && mapped < sizeof baldurusb::ponLogPpids / sizeof baldurusb::ponLogPpids[0] &&
         (apid[mapped] = spmiFindApid(gIo, a, baldurusb::ponLogPpids[mapped]).apid) >= 0)
    ++mapped;
  uint8_t header[3];
  if (!mapped || spmiReadStable(gIo, apid[0], kPonCount, header, sizeof header) != ReadResult::ok) return;
  p.ponNow = ponPosition(header, mapped);
  p.ponBlocks = header[0] + 1u;
  const unsigned size = p.ponBlocks * kPonBlockBytes;
  if (p.ponNow < 0 || !p.outstanding() || p.bytes[2] >= size) return;
  const unsigned all = ponPushed(p.bytes[2], unsigned(p.ponNow), p.ponBlocks), n = all < capacity ? all : capacity;
  for (unsigned i = 0; i < n; ++i) {
    unsigned block = 0;
    uint8_t reg = 0;
    ponAt((p.bytes[2] + i) % size, block, reg);
    if (spmiRead(gIo, apid[block], reg, &pushed[i], 1) != ReadResult::ok) return;
  }
  p.ponRecords = pushed;
  p.ponRecordBytes = n;
}

// At the start of the boot: the previous boot's trace reported (and published while it names a reset during a loan), then cleared.
void traceBoot(IOService *self)
{
  using namespace trace;
  Previous p;
  bool read = true;
  for (unsigned i = 0; i < kBytes && read; ++i)
    read = !sm8750_sdam_read8(baldurusb::traceSdamPpid, uint8_t(baldurusb::traceSdamOffset + i), &p.bytes[i]);
  uint8_t pushed[kPonReportBytes];
  ponRead(p, pushed, sizeof pushed);
  gPonPos = p.ponNow < 0 ? 0xff : uint8_t(p.ponNow);
  if (!read) {
    note("trace: SDAM2 %#x..%#x does not read: no trace this boot", baldurusb::traceSdamOffset, baldurusb::traceSdamOffset + kBytes - 1);
    return;
  }
  char line[kLineMax + 1];
  reportLine(line, sizeof line, p);
  note("%s", line);
  if (ponLine(line, sizeof line, p)) note("%s", line);
  if (p.outstanding()) {
    char text[2 * kLineMax];
    const size_t n = describe(text, sizeof text, p);
    if (n + 2 < sizeof text) {
      text[n] = ';';
      text[n + 1] = ' ';
      describePon(text + n + 2, sizeof text - n - 2, p);
    }
    self->setProperty("sm8750-usbhost-last-reset", text);
    self->setProperty("sm8750-usbhost-last-step", p.bytes[0], 8);
  }
  for (unsigned i = 0; i < kBytes; ++i) (void)sm8750_sdam_write8(baldurusb::traceSdamPpid, uint8_t(baldurusb::traceSdamOffset + i), 0);
  gTraceTick = thread_call_allocate(traceTick, nullptr);
}

// The controller class level 6 attaches to the nub: Apple's own (path A1) or our three-override subclass (path A2,
// sm8750-usbhost-a2=1; docs/drivers/usb-host.md §5.4), each with the kext that defines it.
const char *controllerClass() { return gArgs.a2 ? "Sm8750XhciHost" : "AppleUSBXHCI"; }
const char *controllerKext() { return gArgs.a2 ? "org.baldur.driver.Sm8750XhciHost" : "com.apple.driver.usb.AppleUSBXHCI"; }

// The controller class's kext and metaclass: Apple's is loaded on demand (its libraries: IOUSBHostFamily, IOAccessoryManager,
// IOPortFamily, ...); ours is in the collection and loaded at boot (it names those libraries itself), so the load is a no-op.
bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(controllerKext());
  const OSSymbol *name = OSSymbol::withCString(controllerClass());
  const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  if (name) name->release();
  note("%s: kext load %#x, class %s (instance size %u)%s", controllerClass(), loaded, meta ? "registered" : "NOT registered",
       meta ? meta->getClassSize() : 0,
       meta ? (gArgs.a2 ? " (path A2: our subclass of the collection's AppleUSBXHCI; 3976 = 0xf88 is the original's size)" : "")
            : (gArgs.a2 ? ": this collection has no Sm8750XhciHost (SM8750_USBHOST_A2=1 links it)"
                        : ": the host stack is not in this kernel collection (SM8750_USBHOST_STACK=1)"));
  return meta != nullptr;
}

// sm8750-usbhost-attach=2: the class by name, as QcomDwc3 starts its subclass (init, attach, start), without one.
IOService *attachDirect(Sm8750UsbHostNub *nub)
{
  OSObject *object = OSMetaClass::allocClassWithName(controllerClass());
  IOService *driver = OSDynamicCast(IOService, object);
  if (!driver) {
    note("attach: allocClassWithName(%s) gave %s: an abstract class?%s", controllerClass(), object ? "no IOService" : "nothing",
         gArgs.a2 ? " (our own subclass is concrete: a missing class means it is not in this collection)"
                  : " (A1 cannot work then; path A2 gives a concrete subclass: sm8750-usbhost-a2=1)");
    OSSafeReleaseNULL(object);
    return nullptr;
  }
  OSDictionary *table = OSDictionary::withCapacity(4);
  if (table) {
    const char *const pairs[3][2] = {{"IOClass", controllerClass()}, {"IOProviderClass", "Sm8750UsbHostNub"},
                                     {"CFBundleIdentifier", controllerKext()}};
    for (const auto &pair : pairs) {
      const OSSymbol *value = OSSymbol::withCStringNoCopy(pair[1]);
      if (value) {
        table->setObject(pair[0], value);
        value->release();
      }
    }
  }
  const bool initialised = driver->init(table);
  OSSafeReleaseNULL(table);
  bool started = false;
  if (initialised && driver->attach(nub)) {
    started = driver->start(nub);
    if (!started) driver->detach(nub);
  }
  note("attach: %s allocated (%u bytes), init %u, start %s", controllerClass(), driver->getMetaClass()->getClassSize(), initialised,
       started ? "true" : "FALSE");
  if (!started) {
    driver->release();
    return nullptr;
  }
  driver->registerService();
  return driver;   // retained (allocation reference)
}

struct AppleState {
  uint32_t usbcmd, usbsts, portsc[4], pmsc[2], hlpmc[2], power, devices, vidPid, mfindex, iman;
  uint64_t dcbaap, erstba, erdp;
};
AppleState appleState(const Xhci &x, bool scanDevices = true)
{
  AppleState s = {};
  const XhciAt at = xhciAt(x);
  s.usbcmd = load(at.op + kOpUsbCmd);
  s.usbsts = load(at.op + kOpUsbSts);
  for (unsigned i = 0; i < 4 && i < x.maxPorts; ++i) s.portsc[i] = load(portscAt(x, i + 1));
  for (unsigned i = 0; i < 2 && i < x.maxPorts; ++i) {
    s.pmsc[i] = load(portscAt(x, i + 1) + kPortPmsc);
    s.hlpmc[i] = load(portscAt(x, i + 1) + kPortHlpmc);
  }
  s.dcbaap = rd64(gHal, at.op + kOpDcbaap);
  s.erstba = rd64(gHal, at.rt + kRtIr0 + kIrErstba);
  s.erdp = rd64(gHal, at.rt + kRtIr0 + kIrErdp) & ~0xfull;
  s.mfindex = load(at.rt + kRtMfindex);
  s.iman = load(at.rt + kRtIr0 + kIrIman);
  s.power = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : ~0u;
  const bool anyConnected = ((s.portsc[0] | s.portsc[1]) & kPortCcs) != 0;
  if (scanDevices || shouldScanUsbDevices(anyConnected, 0u)) {
    s.devices = usbDevices(&s.vidPid);
  }
  return s;
}
void appleLine(const char *when, const AppleState &s)
{
  const NubIrq &q = gNubIrq;
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x IMAN %08x MFINDEX %04x PORTSC %08x %08x ERDP %#llx; power state %d; "
       "USB devices %u (last %04x:%04x)", when, s.usbcmd, s.usbsts, s.iman, s.mfindex, s.portsc[0], s.portsc[1],
       (unsigned long long)s.erdp, int(s.power), s.devices, s.vidPid >> 16, s.vidPid & 0xffff);
  note("Apple xHCI %s: DCBAAP %#llx ERSTBA %#llx (%s); interrupt %s: %llu entries %llu strays %llu polls %llu delivered, %llu enables "
       "(%llu refused) %llu disables, %llu registered %llu unregistered",
       when, (unsigned long long)s.dcbaap, (unsigned long long)s.erstba,
       ((s.dcbaap | s.erstba | s.erdp) >> 32) ? "64-bit addresses: the write order matters" : "below 4 GiB",
       q.src.registers ? nubPath() : "not registered", (unsigned long long)q.entries, (unsigned long long)q.strays,
       (unsigned long long)q.polls, (unsigned long long)q.src.delivered, (unsigned long long)q.src.enables,
       (unsigned long long)q.src.refused, (unsigned long long)q.src.disables, (unsigned long long)q.src.registers,
       (unsigned long long)q.src.unregisters);
  note("Apple xHCI %s: PORTPMSC %08x %08x (hardware LPM %u %u, L1S %u %u) PORTHLPMC %08x %08x", when, s.pmsc[0], s.pmsc[1],
       (s.pmsc[0] & kPmscHle) != 0, (s.pmsc[1] & kPmscHle) != 0, s.pmsc[0] & kPmscL1sMask, s.pmsc[1] & kPmscL1sMask, s.hlpmc[0],
       s.hlpmc[1]);
}

// Where Apple's controller sits in the power plane: a child that needs its parent's power stays at state 0 when it has no parent
// or the parent is off (IOServicePM). Registry reads only: no PM call that takes the PM work loop's gate.
void applePmLine(const char *when)
{
  if (!gAppleXhci) return;
  IORegistryEntry *link = gAppleXhci->getParentEntry(gIOPowerPlane);
  IOService *parent = link ? OSDynamicCast(IOService, link->getParentEntry(gIOPowerPlane)) : nullptr;
  note("Apple xHCI %s: power state %u, power plane %s, parent %s (power state %ld)", when, unsigned(gAppleXhci->getPowerState()),
       gAppleXhci->inPlane(gIOPowerPlane) ? "yes" : "NO", parent ? parent->getName() : "-",
       parent ? long(parent->getPowerState()) : -1L);
}

// Level 6 after the switch: the gate, the nub, Apple's xHCI on it (stages 30..32); appleTick is one sample of the watch (stage 33).
bool appleUp()
{
  gNubIrq.src.open();
  for (int i = 0; i < kNubSources - 1; ++i) gNubIrq.sec[i].open();
  gNubIrq.storm.count = 0;
  gNubIrq.storm.start = 0;
  gNubIrq.logged = 0;
  stage(30, "the host stack's gate resource Sm8750UsbHostStack (IOUSBHostFamily's and IOUSBMassStorageDriver's resource personalities)");
  IOService::publishResource(kStackGate);
  // AppleUSBHostResources and AppleUSBHostResourcesTypeC share one match category on IOResources: one of them starts.
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  note("stack: %s %s", resources ? resources->getMetaClass()->getClassName() : "AppleUSBHostResources",
       resources ? "up (IOUSBHostFamily loaded through the gate)" :
                   "not up within 11 s (no IOUSBHostFamily in this kernel collection: SM8750_USBHOST_STACK=1, or its personality's gate)");
  const bool resourcesReady = resources != nullptr;
  OSSafeReleaseNULL(resources);
  if (!resourcesReady || !controllerClassPresent()) return false;
  const OSObject *cable = IOService::getResourceService()->getProperty("AppleUSBCableType");
  const OSString *cableName = OSDynamicCast(OSString, cable);   // an OSSymbol too
  note("stack: resource AppleUSBCableType %s", cableName ? cableName->getCStringNoCopy() : cable ? "(not a string)" : "(none)");
  const bool present = controllerClassPresent();
  stage(31, "Sm8750UsbHostNub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0");
  gNub = makeNub();
  if (!gNub) {
    stage(-31, "the nub could not be made or attached");
    return false;
  }
  // sm8750.dtsi snps,usb2-lpm-disable (XHCI_HW_LPM_DISABLE): keep AppleUSBXHCI off USB 2.0 hardware LPM.
  gNub->setProperty("UsbHostControllerUSB2LPMPolicy", uint64_t(0), 32);
  note("nub: %s attached to the platform expert (memory %#llx + %#x, interrupt 0 = %s)", gNub->getName(), (unsigned long long)kXhci,
       kXhciBytes, gArgs.irq ? "SPI 133 through ArmCpu, polled if Sm8750Dwc3 has it" : "polled (sm8750-usbhost-irq=0)");
  char what[160] = "nub only (sm8750-usbhost-attach=0)";
  if (gArgs.attach == 1)
    snprintf(what, sizeof what, "%s through its personality (registerService)", controllerClass());
  else if (gArgs.attach == 2)
    snprintf(what, sizeof what, "%s allocated by name, init/attach/start (no personality)", controllerClass());
  else if (gArgs.attach == 3)
    snprintf(what, sizeof what, "%s through its personality, then allocated by name if no client matched (one boot answers both)",
             controllerClass());
  stage(32, what);
  if (gArgs.attach == 0) {
    note("attach: none (sm8750-usbhost-attach=0): the nub is not registered");
  } else if (!present) {
    note("attach: skipped: no %s class", controllerClass());
  } else if (gArgs.attach == 2) {
    gAppleXhci = attachDirect(gNub);
  } else {
    gNub->registerService();
    for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
      IOSleep(100);
      gAppleXhci = copyClient(gNub);
    }
    note("attach: %s", gAppleXhci ? "a client on the nub" :
         gArgs.attach == 3 ? "no client within 10 s (the personality did not match, or its start failed): allocating the class by "
                             "name now (sm8750-usbhost-attach=3)"
                           : "no client within 10 s (the personality did not match, or its start failed: "
                             "sm8750-usbhost-attach=2 logs the allocation and start)");
    // sm8750-usbhost-attach=3: one boot answers both questions - did IOKit matching find our personality, and does the class's
    // start() accept this nub at all (the matching path keeps IOKit's own reasons out of sight).
    if (!gAppleXhci && gArgs.attach == 3) note("attach: no direct fallback while asynchronous matching may still own the nub");
  }
  if (gAppleXhci)
    note("attach: client %s, power state %u", gAppleXhci->getMetaClass()->getClassName(), unsigned(gAppleXhci->getPowerState()));
  if (!gAppleXhci) return false;
  return strcmp(gAppleXhci->getMetaClass()->getClassName(), controllerClass()) == 0;
}

volatile uint32_t gAppleStarted;
void appleStartThread(void *, wait_result_t)
{
  const bool ok = appleUp();
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}
// Returns -1 while a start is still executing: caller must retain the controller. The root ports are traced meanwhile: Apple's
// driver resets and enumerates an attached device as soon as it runs.
int appleUpBounded(uint64_t deadline, const Xhci &x)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, nullptr, &t) != KERN_SUCCESS) return 0;
  thread_deallocate(t);
  const uint64_t local = nowMs() + 25000;
  const uint64_t end = deadline < local ? deadline : local;
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) && nowMs() < end) {
    IOSleep(10);
    traceSample(x);
  }
  const uint32_t result = __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE);
  return result == 1 ? 1 : result == 2 ? 0 : -1;
}

void baldurSetWfiHold(bool want);

struct AppleWatch {
  AppleState last;
  uint64_t start, lastLine;
};
void appleWatchBegin(const Xhci &x, AppleWatch &w)
{
  stage(33, "watch of Apple's xHCI (registers from our side, interrupt counts, IOUSBHostDevice services)");
  w.last = appleState(x);
  if (gArgs.baldur) {
    // Release startup WFI hold immediately if no root port is connected (avoid 1 s delay).
    const bool anyConnected = ((w.last.portsc[0] | w.last.portsc[1]) & kPortCcs) != 0;
    baldurSetWfiHold(anyConnected);
    gBaldurDwell.begin(anyConnected, nowMs());
  }
  appleLine("+0 s", w.last);
  applePmLine("+0 s");
  if (gSelfService) {
    char live[240];
    snprintf(live, sizeof live, "host live | %s %s | USBCMD %08x USBSTS %08x | PORTSC %08x %08x | USB devices %u (last %04x:%04x) | irq %s",
             controllerClass(), gAppleXhci ? "attached" : "not attached", w.last.usbcmd, w.last.usbsts, w.last.portsc[0], w.last.portsc[1],
             w.last.devices, w.last.vidPid >> 16, w.last.vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-");
    gSelfService->setProperty("sm8750-usbhost-host", live);
  }
  w.start = w.lastLine = nowMs();
}
extern "C" void baldur_cpuidle_wfi_hold(void);
extern "C" void baldur_cpuidle_wfi_release(void);
static bool gBaldurWfiHeld = false;

void baldurSetWfiHold(bool want)
{
  if (!gArgs.baldur || want == gBaldurWfiHeld) return;
  gBaldurWfiHeld = want;
  if (want) baldur_cpuidle_wfi_hold();
  else baldur_cpuidle_wfi_release();
}

IOLock *gBaldurPmLock;
sm8750irq::Waiter gBaldurPmWake;
BaldurHostSleep gBaldurPm;

void publishBaldurPm(IOService *self, const char *detail, unsigned devices, uint32_t vidPid)
{
  if (!self) return;
  HostPmState st = HostPmState::idle;
  uint32_t sleeps = 0, wakes = 0, tdOk = 0, tdFail = 0, rsOk = 0, rsFail = 0;
  uint64_t downMs = 0, upMs = 0;
  bool smmuRestored = false;
  if (gBaldurPmLock) {
    IOLockLock(gBaldurPmLock);
    st = gBaldurPm.state;
    sleeps = gBaldurPm.sleeps;
    wakes = gBaldurPm.wakes;
    tdOk = gBaldurPm.teardownOk;
    tdFail = gBaldurPm.teardownFail;
    rsOk = gBaldurPm.restoreOk;
    rsFail = gBaldurPm.restoreFail;
    downMs = gBaldurPm.lastDownMs;
    upMs = gBaldurPm.lastUpMs;
    smmuRestored = gBaldurPm.lastSmmuRestored;
    IOLockUnlock(gBaldurPmLock);
  }
  char buf[260];
  snprintf(buf, sizeof buf,
           "state=%s (%s) sleeps=%u (ok=%u fail=%u last=%llums) wakes=%u (ok=%u fail=%u last=%llums smmu=%s) devs=%u (%04x:%04x) g30=%u",
           hostPmStateName(st), detail ? detail : "-", sleeps, tdOk, tdFail, (unsigned long long)downMs,
           wakes, rsOk, rsFail, (unsigned long long)upMs, smmuRestored ? "restored" : "intact",
           devices, vidPid >> 16, vidPid & 0xffffu, gBaldurUsbPort);
  self->setProperty("sm8750-usbhost-pm", buf);
}

bool baldurSleepWanted()
{
  if (!gBaldurPmLock) return false;
  IOLockLock(gBaldurPmLock);
  const bool w = gBaldurPm.sleepWanted;
  IOLockUnlock(gBaldurPmLock);
  return w;
}

bool baldurGadgetLinkActive();

// One sample: a line when something changed, or every 30 s.
void appleTick(const Xhci &x, AppleWatch &w)
{
  const AppleState s = appleState(x, shouldScanUsbDevices(false, w.last.devices));
  if (gArgs.baldur) {
    // Auto-route between bottom (gpio30=0) and side (gpio30=1) USB-C ports only when baldur-usb-port=auto
    // and neither host port nor Sm8750Dwc3 gadget link is active.
    const bool anyConnected = ((s.portsc[0] | s.portsc[1]) & kPortCcs) != 0;
    baldurSetWfiHold(anyConnected);
    if (gArgs.level != 4 && gArgs.usbPort < 0) {
      if (gBaldurDwell.change(anyConnected || baldurGadgetLinkActive(), nowMs()))
        baldurSetUsbPort(gBaldurUsbPort ^ 1u);
    }
  }
  const AppleState &last = w.last;
  const bool changed = s.usbcmd != last.usbcmd || (s.usbsts & ~kUsbStsEint) != (last.usbsts & ~kUsbStsEint) || s.portsc[0] != last.portsc[0] ||
                       s.portsc[1] != last.portsc[1] || s.dcbaap != last.dcbaap || s.erstba != last.erstba || s.power != last.power ||
                       s.devices != last.devices || s.vidPid != last.vidPid ||
                       (((s.pmsc[0] ^ last.pmsc[0]) | (s.pmsc[1] ^ last.pmsc[1])) & ~kPmscL1sMask) != 0;   // L1S alone: the 30 s line
  if (changed || nowMs() - w.lastLine >= 30000) {
    char when[32];
    const uint64_t at = nowMs() - w.start;
    snprintf(when, sizeof when, "+%llu.%01llu s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    appleLine(when, s);
    if (s.power != last.power) applePmLine(when);
    if (gSelfService) {
      const uint32_t fsr = (gArgs.baldur && gSmmu.va && gBaldurIdentityTx.ready) ? smmuRd(gBaldurIdentityPlan.cb() + kCbFsr) : 0u;
      const uint32_t iman1 = gNubIrq.rtVa ? rd32(uintptr_t(gNubIrq.rtVa) + 0x40u) : 0u;
      const uint32_t iman2 = gNubIrq.rtVa ? rd32(uintptr_t(gNubIrq.rtVa) + 0x60u) : 0u;
      char live[360];
      snprintf(live, sizeof live, "host live %s | %s %s | USBCMD %08x USBSTS %08x | PORTSC %08x %08x | USB devices %u (last %04x:%04x) | irq %s (%llu sec=%llu/%llu reg=%llu m0=%llu iman=%x/%x/%x) | g30=%u FSR %08x",
               when, controllerClass(), gAppleXhci ? "attached" : "not attached", s.usbcmd, s.usbsts, s.portsc[0], s.portsc[1],
               s.devices, s.vidPid >> 16, s.vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-", (unsigned long long)gNubIrq.entries,
               (unsigned long long)gNubIrq.secCalls, (unsigned long long)gNubIrq.secPolls, (unsigned long long)gNubIrq.secRegs,
               (unsigned long long)gNubIrq.missed0, s.iman, iman1, iman2, gBaldurUsbPort, fsr);
      gSelfService->setProperty("sm8750-usbhost-host", live);
    }
    w.lastLine = nowMs();
  }
  w.last = s;
}
// The end of Apple's session: the nub terminated (Apple's family stops its devices and the controller), then halted and reset.
volatile uint32_t gAppleTerminated;
sm8750irq::Waiter gAppleTermWake;
void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<Sm8750UsbHostNub *>(arg);
  const bool ok = nub->terminate(kIOServiceSynchronous);
  __atomic_store_n(&gAppleTerminated, ok ? 1u : 2u, __ATOMIC_RELEASE);
  gAppleTermWake.kick();
  nub->release();
  if (ok && gBaldurPmLock) gBaldurPmWake.kick();
}
// Apple's driver is stopped with its interrupt still delivered (a device's slots and endpoints are torn down with commands whose
// completions are events), and the session's delivery is closed after it; an unconfirmed stop closes it too.
bool appleDown(const Xhci &x)
{
  const auto closed = [](bool ok) {
    if (!nubQuiesce(true)) {
      note("usb-a2b interrupt delivery drain unconfirmed; controller held");
      return false;
    }
    return ok;
  };
  if (gNub) {
    __atomic_store_n(&gAppleTerminated, 0u, __ATOMIC_RELEASE);
    const uint32_t termSeen = gAppleTermWake.now();
    thread_t thread = nullptr;
    gNub->retain();
    if (kernel_thread_start(appleTerminate, gNub, &thread) != KERN_SUCCESS) { gNub->release(); return closed(false); }
    thread_deallocate(thread);
    const uint64_t end = nowMs() + 5000;
    while (!__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE)) {
      const uint64_t cur = nowMs();
      if (cur >= end) break;
      const uint32_t rem = uint32_t(end - cur);
      gAppleTermWake.wait(termSeen, rem > 500u ? 500u : rem);
    }
    if (__atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) != 1) {
      note("usb-a2b Apple termination unconfirmed; controller/DMA held for boot guard");
      return closed(false);
    }
    note("usb-a2b nub terminated: Apple stop completed");
  }
  if (!closed(true)) return false;
  OSSafeReleaseNULL(gNub);
  baldurSetWfiHold(false);
  OSSafeReleaseNULL(gAppleXhci);
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
  return st.ok;
}

void appleStack(const Xhci &x, uint32_t seconds)
{
  appleUp();
  AppleWatch w;
  appleWatchBegin(x, w);
  const uint64_t end = gHostDeadline ? gHostDeadline : w.start + uint64_t(seconds) * 1000;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    appleTick(x, w);
  }
}

bool baldurSwitchHost(SwitchResult &sw)
{
  if (hostSwitchLogged(sw)) return true;
  // On SM8850 if UTMI-as-PIPE prevented DCTL.CSFTRST (e.g. QMP PIPE was active), retry once with QMP PIPE.
  if (gArgs.baldur && gArgs.utmi && !sw.csftrst) {
    using namespace sm8750hw;
    const uint64_t cfg = kQscratch + kQsGeneralCfg;
    store(cfg, load(cfg) | kQsPipeUtmiClkDis);
    IODelay(100);
    store(cfg, load(cfg) & ~(kQsPipeUtmiClkSel | kQsPipe3PhystatusSw));
    IODelay(100);
    store(cfg, load(cfg) & ~kQsPipeUtmiClkDis);
    IODelay(1000);
    gArgs.utmi = 0;
    return hostSwitchLogged(sw);
  }
  return false;
}

bool baldurStartHardware(SwitchResult &sw, Xhci &x, bool isWake, bool *smmuRestored)
{
  gHostDeadline = nowMs() + 365ull * 86400ull * 1000ull;
  if (gNub || gAppleXhci) return false; // never reinitialize over an unfinished session
  if (isWake && !baldurVerifyOrRestoreSmmu(smmuRestored)) return false;
  baldurPrepHostPhy();
  if (!baldurSwitchHost(sw)) return false;
  x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    return false;
  }
  if (gArgs.probe) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    note("baldur %s probe: %s", isWake ? "wake" : "boot", ok ? "PASS" : pr.running ? "FAIL" : "not reached");
    if (pr.running) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
    }
  }
  baldurSetWfiHold(true);
  if (!appleUp()) {
    (void)appleDown(x);
    return false;
  }
  return true;
}

void baldurAppleLoop(Xhci &x, SwitchResult &sw)
{
  AppleWatch w;
  bool watchReady = false;
  unsigned lastWakeDevs = ~0u;
  IOLockLock(gBaldurPmLock);
  const bool startedRunning = (gBaldurPm.state == HostPmState::running);
  IOLockUnlock(gBaldurPmLock);
  if (startedRunning) {
    appleWatchBegin(x, w);
    watchReady = true;
    publishBaldurPm(gSelfService, "boot-up", w.last.devices, w.last.vidPid);
  }
  while (nowMs() < gHostDeadline) {
    const uint32_t seen = gBaldurPmWake.now();
    // If an earlier timed-out appleTerminate thread has since completed, finish releasing the old nub.
    if (gNub && __atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) == 1u) {
      IOLockLock(gBaldurPmLock);
      const bool wasStuck = gBaldurPm.beginLateStop();
      IOLockUnlock(gBaldurPmLock);
      if (wasStuck) {
        note("baldur pm: late nub termination finished; releasing old nub");
        if (!nubQuiesce(true)) {
          note("baldur pm: interrupt drain pending, keeping old nub");
          IOLockLock(gBaldurPmLock);
          void *ack = gBaldurPm.finishLateStop(false);
          IOLockUnlock(gBaldurPmLock);
          if (ack) acknowledgeSleepWakeNotification(ack);
          gBaldurPmWake.wait(seen, 60000);
          continue;
        }
        OSSafeReleaseNULL(gNub);
        OSSafeReleaseNULL(gAppleXhci);
        baldurSetWfiHold(false);
        const StopResult st = xhciStop(gHal, x);
        if (!st.ok) note("baldur pm: late xHCI stop unconfirmed; keeping host parked");
        IOLockLock(gBaldurPmLock);
        void *ack = gBaldurPm.finishLateStop(st.ok);
        IOLockUnlock(gBaldurPmLock);
        if (ack) acknowledgeSleepWakeNotification(ack);
      }
    }
    IOLockLock(gBaldurPmLock);
    const HostPmStep step = gBaldurPm.nextStep();
    IOLockUnlock(gBaldurPmLock);
    if (step == HostPmStep::teardown) {
      const uint64_t t0 = nowMs();
      note("baldur pm: system will sleep -> tearing down xHCI host session cleanly");
      const bool downOk = appleDown(x);
      const uint64_t downMs = nowMs() - t0;
      const bool nubGone = (gNub == nullptr);
      IOLockLock(gBaldurPmLock);
      void *ref = gBaldurPm.finishTeardown(downOk, downMs, nubGone);
      const uint32_t sleepNo = gBaldurPm.sleeps;
      IOLockUnlock(gBaldurPmLock);
      watchReady = false;
      publishBaldurPm(gSelfService, downOk ? "asleep" : "teardown-warn", 0, 0);
      note("baldur pm: sleep #%u teardown %s in %llu ms (nub=%s); acknowledging sleep",
           sleepNo, downOk ? "ok" : "WARN", (unsigned long long)downMs, nubGone ? "gone" : "held");
      if (ref) acknowledgeSleepWakeNotification(ref);
      continue;
    }
    if (step == HostPmStep::restore) {
      const uint64_t t0 = nowMs();
      note("baldur pm: system woke -> restoring SM8850 USB host (SMMU + PHY + DWC3 + %s)", controllerClass());
      bool smmuRestored = false;
      const bool upOk = baldurStartHardware(sw, x, true, &smmuRestored);
      const uint64_t upMs = nowMs() - t0;
      IOLockLock(gBaldurPmLock);
      void *ref = gBaldurPm.finishRestore(upOk, upMs, smmuRestored, gNub != nullptr);
      const uint32_t wakeNo = gBaldurPm.wakes, retriesLeft = gBaldurPm.retriesLeft;
      IOLockUnlock(gBaldurPmLock);
      if (ref) acknowledgeSleepWakeNotification(ref);
      if (upOk) {
        appleWatchBegin(x, w);
        watchReady = true;
        lastWakeDevs = w.last.devices;
        publishBaldurPm(gSelfService, "restored", w.last.devices, w.last.vidPid);
        note("baldur pm: wake #%u restored in %llu ms (%s attached, g30=%u, smmu=%s)",
             wakeNo, (unsigned long long)upMs, controllerClass(), gBaldurUsbPort, smmuRestored ? "restored" : "intact");
      } else {
        watchReady = false;
        publishBaldurPm(gSelfService, "restore-failed", 0, 0);
        note("baldur pm: wake #%u restore FAILED after %llu ms (retries left %u)",
             wakeNo, (unsigned long long)upMs, retriesLeft);
      }
      continue;
    }
    if (step == HostPmStep::retryWait) {
      gBaldurPmWake.wait(seen, 2000);
      IOLockLock(gBaldurPmLock);
      const bool doRetry = gBaldurPm.beginRetry();
      IOLockUnlock(gBaldurPmLock);
      if (doRetry) {
        const uint64_t t0 = nowMs();
        note("baldur pm: retrying SM8850 USB host restore");
        bool smmuRestored = false;
        const bool upOk = baldurStartHardware(sw, x, true, &smmuRestored);
        const uint64_t upMs = nowMs() - t0;
        IOLockLock(gBaldurPmLock);
        void *ref = gBaldurPm.finishRestore(upOk, upMs, smmuRestored, gNub != nullptr);
        const uint32_t wakeNo = gBaldurPm.wakes;
        IOLockUnlock(gBaldurPmLock);
        if (ref) acknowledgeSleepWakeNotification(ref);
        if (upOk) {
          appleWatchBegin(x, w);
          watchReady = true;
          lastWakeDevs = w.last.devices;
          publishBaldurPm(gSelfService, "retry-ok", w.last.devices, w.last.vidPid);
          note("baldur pm: wake #%u retry restored in %llu ms", wakeNo, (unsigned long long)upMs);
        } else {
          publishBaldurPm(gSelfService, "retry-failed", 0, 0);
        }
      }
      continue;
    }
    if (step == HostPmStep::park) {
      gBaldurPmWake.wait(seen, 60000);
      continue;
    }
    // HostPmStep::poll
    uint32_t pollMs = gArgs.period;
    if (watchReady) {
      const HostPollPolicyInput pIn = {
        gArgs.period,
        ((w.last.portsc[0] | w.last.portsc[1]) & kPortCcs) != 0,
        w.last.devices,
        gArgs.usbPort < 0,
        nowMs() - w.start,
      };
      pollMs = computeHostPollPeriodMs(pIn);
    }
    gBaldurPmWake.wait(seen, pollMs);
    if (baldurSleepWanted()) continue;
    if (watchReady) {
      appleTick(x, w);
      if (w.last.devices != lastWakeDevs) {
        lastWakeDevs = w.last.devices;
        publishBaldurPm(gSelfService, "live", w.last.devices, w.last.vidPid);
      }
    }
  }
}

// Levels 5 and 6 after the survey: one host session; *line gets its one-line summary (the sm8750-usbhost-host property).
void hostSession(char *line, size_t size)
{
  const uint32_t session = gArgs.back;
  if (gArgs.baldur && gArgs.level == 6 && !session && gArgs.baldurPm && gBaldurPmLock) {
    for (;;) {
      const uint32_t seen = gBaldurPmWake.now();
      IOLockLock(gBaldurPmLock);
      const bool okStart = gBaldurPm.beginStart();
      IOLockUnlock(gBaldurPmLock);
      if (okStart) break;
      publishBaldurPm(gSelfService, "waiting-wake", 0, 0);
      gBaldurPmWake.wait(seen, 60000);
    }
    SwitchResult sw;
    Xhci x;
    const bool upOk = baldurStartHardware(sw, x, false, nullptr);
    IOLockLock(gBaldurPmLock);
    void *ref = gBaldurPm.finishStart(upOk, gNub != nullptr);
    const bool wantSleep = gBaldurPm.sleepWanted;
    IOLockUnlock(gBaldurPmLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
    if (!upOk && !wantSleep && !gNub) {
      publishBaldurPm(gSelfService, "boot-failed", 0, 0);
      snprintf(line, size, "baldur boot start FAILED (%s)", sw.ok ? "xHCI/Apple attach failed" : sw.why);
      return;
    }
    baldurAppleLoop(x, sw);
    uint32_t vidPid = 0;
    const unsigned devices = usbDevices(&vidPid);
    snprintf(line, size, "baldur host ended | %s %s | USB devices %u (last %04x:%04x)",
             controllerClass(), gAppleXhci ? "attached" : "not attached", devices, vidPid >> 16, vidPid & 0xffff);
    return;
  }
  if (gArgs.baldur && !session) {
    gHostDeadline = nowMs() + 365ull * 86400ull * 1000ull;
    baldurPrepHostPhy();
  } else {
    gHostDeadline = session ? nowMs() + uint64_t(session) * 1000 : 0;
  }
  SwitchResult sw;
  if (!baldurSwitchHost(sw)) {
    snprintf(line, size, "switch FAILED (%s)", sw.why);
    if (gArgs.back && sw.stores) hostEnd(nullptr, sw, true);
    return;
  }
  if (gArgs.level == 5) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    char ports[96] = "-";
    if (pr.running) {
      portsReport(pr, ports, sizeof ports);
      portWatch(pr, session);
    }
    hostEnd(&pr, sw, gArgs.back != 0);
    snprintf(line, size, "switch ok | No-Op %s | ports %s | smmu %s | dma %s | %s", ok ? "PASS" : pr.running ? "FAIL" : "not reached",
             ports, gArgs.smmu == 2 ? "identity" : gArgs.smmu ? "bypass" : "untouched", !gDma.va ? "none" : gDma.below4g ? "<4G" : ">4G",
             gArgs.back ? "back to device" : "host kept");
    return;
  }
  const Xhci x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    snprintf(line, size, "switch ok | xHCI capability words not sane");
    if (gArgs.back) hostEnd(nullptr, sw, true);
    return;
  }
  const char *probe = "skipped";
  if (gArgs.probe) {
    Probe pr;
    probe = xhciProbe(pr) ? "PASS" : pr.running ? "FAIL" : "not reached";
    if (pr.running) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
    }
  }
  appleStack(x, session);
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  snprintf(line, size, "switch ok | probe %s | nub %s | %s %s | USB devices %u (last %04x:%04x) | interrupt %s | %s", probe,
           gNub ? "up" : "none", controllerClass(), gAppleXhci ? "attached" : "not attached", devices, vidPid >> 16,
           vidPid & 0xffff, gNubIrq.src.registers ? nubPath() : "-",
           gArgs.back ? "back to device" : "host kept");
  if (gArgs.back) {
    appleDown(x);
    hostEnd(nullptr, sw, true);
  }
}

// ------------------------------------------------------------------------------------- levels 3 and 4: the port manager (H3/H4)
// Altmode events are delivered by the existing PMIC GLINK owner.
struct RelayMessage {
  uint32_t length;
  uint8_t kind;   // 0 UCSI, 1 port notification
  uint8_t data[SM8750_USBC_MAX_MESSAGE];
};
constexpr unsigned kRelayRing = 8;
struct RelayRx {
  IOSimpleLock *lock;
  RelayMessage ring[kRelayRing];
  unsigned head, count, dropped;
  volatile uint32_t ready, generation, stateMoves;
};
RelayRx gRx;
sm8750irq::Waiter gPortWake;

void rxPush(uint8_t kind, const uint8_t *data, uint32_t length)
{
  if (!gRx.lock || length > SM8750_USBC_MAX_MESSAGE) return;
  IOSimpleLockLock(gRx.lock);
  if (gRx.count < kRelayRing) {
    RelayMessage &m = gRx.ring[(gRx.head + gRx.count) % kRelayRing];
    m.kind = kind;
    m.length = length;
    memcpy(m.data, data, length);
    gRx.count++;
  } else {
    gRx.dropped++;
  }
  IOSimpleLockUnlock(gRx.lock);
  gPortWake.kick();
}
bool rxPop(RelayMessage &out)
{
  IOSimpleLockLock(gRx.lock);
  const bool any = gRx.count != 0;
  if (any) {
    out = gRx.ring[gRx.head];
    gRx.head = (gRx.head + 1) % kRelayRing;
    gRx.count--;
  }
  IOSimpleLockUnlock(gRx.lock);
  return any;
}
extern "C" bool sm8750_usbc_wake_attach(void (*wake)(void *), void *ctx);
void usbcWake(void *) { gPortWake.kick(); }
// Sm8750Power's port events (Sm8750AdspContract.h): each port notification as received (at most its first 32 bytes, the whole of it).
void portEvent(void *, const Sm8750PortEvent *e)
{
  rxPush(1, e->data, e->length < SM8750_PORT_EVENT_MAX ? e->length : SM8750_PORT_EVENT_MAX);
}

// Sleeps until woken or the deadline (ms since boot; 0: no timeout at all).
void portWait(uint32_t seen, uint64_t deadline)
{
  if (deadline) {
    const uint64_t now = nowMs();
    gPortWake.wait(seen, deadline > now ? uint32_t(deadline - now < 600000 ? deadline - now : 600000) : 1);
    return;
  }
  assert_wait((event_t)(uintptr_t)&gPortWake.gen, THREAD_UNINT);
  if (gPortWake.now() != seen) clear_wait(current_thread(), THREAD_AWAKENED);
  else thread_block(THREAD_CONTINUE_NULL);
}

// ---- Sm8750Dwc3 (UsbHandoff.h)
IOService *gDwc3;
// The ask's answer: Sm8750Dwc3's state (kHoOff when it is not there or the switch is off on its side).
void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("Sm8750Dwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}
uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return sm8750usb::kHoOff;
  uint32_t state = sm8750usb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(sm8750usb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), nullptr);
  return r == kIOReturnSuccess ? state : uint32_t(sm8750usb::kHoOff);
}

bool sharedDomain(bool baseline)
{
  dwc3Find();
  sm8750usb::DomainInfo info;
  const bool ok = gDwc3 && gDwc3->callPlatformFunction(sm8750usb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  note("usb-a2b borrower domain %s bank %u ASID %u CDC %u net %u baseline-required %u", ok ? "ready" : "NOT ready",
       info.bank, info.asid, info.configured, info.net, baseline);
  note("usb-a2b domain fault raw %08x fault_bits %08x", info.fsr, info.fsr & kFsrFaults);
  return ok && (!baseline || (info.configured && info.net));
}

bool baldurGadgetLinkActive()
{
  if (!gDwc3) return false;
  sm8750usb::DomainInfo info = {};
  if (gDwc3->callPlatformFunction(sm8750usb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess)
    return info.configured || info.net;
  return false;
}
volatile uint32_t gLoanRequest;
uint64_t gLoanRequestAt;
int loanSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1 || !gArgs.handoff || (!gArgs.diagnosticSeconds || gArgs.diagnosticSeconds > 3600) || !bootArg("sm8750-usbhost-test-loan", 0)) return EINVAL;
  __atomic_store_n(&gLoanRequestAt, nowMs() + 2000, __ATOMIC_RELEASE);
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gLoanRequest, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  gPortWake.kick();
  return 0;
}
struct sysctl_oid gLoanOid;
void registerLoanSysctl()
{
  gLoanOid.oid_parent = &sysctl__kern_children;
  gLoanOid.oid_number = OID_AUTO;
  gLoanOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gLoanOid.oid_name = "sm8750_usbhost_loan";
  gLoanOid.oid_handler = loanSysctl;
  gLoanOid.oid_fmt = "I";
  gLoanOid.oid_descr = "Request one bounded USB diagnostic loan";
  gLoanOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gLoanOid);
}
ControllerLoan gLoan;
bool gReturnSafe = true;
const char *gLoanFailure = "none";

// ---- dual-port HS mux (TLMM GPIO 30 on SM8850 baldur: 0=bottom USB3.2+DP, 1=side USB2.0)
struct BaldurTlmmHal {
  uint32_t rd(uint64_t addr) const { return load(addr); }
  void wr(uint64_t addr, uint32_t v) const { store(addr, v); }
};
uint32_t gMuxPolicy = 0;
uint32_t gSideDeviceEnabled = 1u;
bool gMuxHigh = false;
uint8_t gActiveHostPort = 0;
uint8_t gActiveDevicePort = 1;
bool gMuxRouteUnconfirmed = false;
bool gDeviceReclaimPending = false;
bool gMuxSysctlsRegistered = false;
struct sysctl_oid gMuxOid, gSideDeviceOid;

void dwc3SetDevicePort(uint8_t port)
{
  dwc3Find();
  if (!gDwc3) return;
  (void)gDwc3->callPlatformFunction(sm8750usb::kDevicePortFunction, false,
                                    reinterpret_cast<void *>(uintptr_t(sm8750usb::sanitizeDevicePort(port))),
                                    nullptr, nullptr, nullptr);
}

bool baldurApplyMux(bool high)
{
  const BaldurTlmmHal hal{};
  const bool ok = setHsMuxLevel(hal, kBaldurMuxGpio, high);
  if (ok) {
    gMuxHigh = high;
    gBaldurUsbPort = high ? 1u : 0u;
    gMuxRouteUnconfirmed = false;
  } else {
    bool rdOk = false;
    const bool hwHigh = readHsMuxHigh(hal, kBaldurMuxGpio, &rdOk);
    if (rdOk) {
      gMuxHigh = hwHigh;
      gBaldurUsbPort = hwHigh ? 1u : 0u;
    }
    gMuxRouteUnconfirmed = true;
  }
  return ok;
}

bool baldurReclaimToDevice(uint8_t devicePort)
{
  gActiveDevicePort = sm8750usb::sanitizeDevicePort(devicePort);
  dwc3SetDevicePort(gActiveDevicePort);
  const bool reclaimed = dwc3Ask(sm8750usb::kAskReclaim, 5000) == sm8750usb::kHoDevice;
  gDeviceReclaimPending = !reclaimed;
  return reclaimed;
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  SwitchResult sw;
  Probe pr;
  Xhci x;
  AppleWatch apple;
  uint64_t nextPoll = 0, start = 0;
  uint32_t last[16] = {};
  unsigned changes = 0, sessions = 0;
};
LiveHost gLive;

// Glitch-free Device-mode port switch (bottom <-> side) while xHCI is inactive:
// parks Sm8750Dwc3, flips TLMM GPIO 30, informs Sm8750Dwc3 which UCSI presence resource to watch,
// then reclaims so the PC enumerates cleanly without touching Host mode.
bool switchDevicePort(IOService *self, uint8_t targetPort)
{
  using namespace sm8750usb;
  if (!gArgs.baldur || gLive.active) return false;
  targetPort = sanitizeDevicePort(targetPort);
  uint32_t st = dwc3Ask(kAskRelease, 2000);
  if (st == kHoDevice || st == kHoReleasing) st = dwc3Ask(kAskCancel, 5000);
  if (!handoffCoreFree(true, st)) {
    if (handoffNeedsReclaimRecovery(st)) {
      const bool recovered = baldurReclaimToDevice(gActiveDevicePort);
      note("hs-mux: device port %u switch deferred (%s, recovery=%s)",
           targetPort, handoffStateName(st), recovered ? "device" : "failed");
    } else {
      note("hs-mux: device port %u switch deferred (%s)", targetPort, handoffStateName(st));
    }
    return false;
  }
  const bool wantHigh = (targetPort == 2u);
  bool muxOk = baldurApplyMux(wantHigh);
  if (muxOk) {
    gActiveDevicePort = targetPort;
  } else if (wantHigh && baldurApplyMux(false)) {
    gActiveDevicePort = 1u;
  } else {
    gActiveDevicePort = gMuxHigh ? 2u : 1u;
  }
  IOSleep(2);
  const bool reclaimed = baldurReclaimToDevice(gActiveDevicePort);
  note("hs-mux: device mode routed -> port %u (%s, GPIO30=%u, %s, reclaim=%s)",
       gActiveDevicePort, gActiveDevicePort == 2 ? "side USB 2.0" : "bottom",
       unsigned(gMuxHigh), muxOk ? "ok" : "READBACK MISMATCH",
       reclaimed ? "device" : "failed");
  self->setProperty("sm8750-usbhost-device-port", uint64_t(gActiveDevicePort), 32);
  return muxOk && reclaimed;
}

int muxSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gMuxPolicy, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || value > 2) return EINVAL;
  __atomic_store_n(&gMuxPolicy, uint32_t(value), __ATOMIC_RELEASE);
  gPortWake.kick();
  return 0;
}

int sideDeviceSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gSideDeviceEnabled, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&gSideDeviceEnabled, uint32_t(value), __ATOMIC_RELEASE);
  gPortWake.kick();
  return 0;
}

void registerMuxSysctls()
{
  if (gMuxSysctlsRegistered) return;
  gMuxOid = {};
  gMuxOid.oid_parent = &sysctl__kern_children;
  gMuxOid.oid_number = OID_AUTO;
  gMuxOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gMuxOid.oid_name = "sm8750_usbhost_mux_policy";
  gMuxOid.oid_handler = muxSysctl;
  gMuxOid.oid_fmt = "I";
  gMuxOid.oid_descr = "Baldur dual USB-C GPIO 30 mux policy (0=auto, 1=bottom, 2=side)";
  gMuxOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gMuxOid);

  gSideDeviceOid = {};
  gSideDeviceOid.oid_parent = &sysctl__kern_children;
  gSideDeviceOid.oid_number = OID_AUTO;
  gSideDeviceOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gSideDeviceOid.oid_name = "sm8750_usbhost_side_device";
  gSideDeviceOid.oid_handler = sideDeviceSysctl;
  gSideDeviceOid.oid_fmt = "I";
  gSideDeviceOid.oid_descr = "Route USB 2.0 Device mode to side port when bottom port is PD charging or idle (0=off, 1=on)";
  gSideDeviceOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gSideDeviceOid);
  gMuxSysctlsRegistered = true;
}

void loanFailure(const char *step)
{
  gLoanFailure = step;
  note("usb-a2d loan FAIL step=%s stage=%d now-ms=%llu deadline-ms=%llu [Sm8750UsbLoanA2d]", step,
       sm8750_usbhost_stage, (unsigned long long)nowMs(), (unsigned long long)gLoan.deadline);
}

// Host mode now (the switch, then our probe or Apple's xHCI). False: it did not work and the core is back in device mode.
bool liveUp(LiveHost &h, uint8_t targetPort = 1u)
{
  h.sessions++;
  gReturnSafe = true;
  if (gLoan.deadline && nowMs() >= gLoan.deadline) { loanFailure("loan-deadline"); return false; }
  if (gArgs.baldur && baldurSleepWanted()) { loanFailure("sleep-pending"); return false; }
  if (gArgs.handoff == 6) {
    if (!sharedDomain(false)) { loanFailure("shared-domain"); return false; }
    if (!controllerClassPresent()) { loanFailure("apple-class"); return false; }
  }
  note("hand-off: host session %u (port %u): %s", h.sessions, targetPort,
       gArgs.handoff == 6 ? "the switch, then Apple's xHCI on the nub" : "the switch, then our xHCI probe");
  if (gArgs.baldur) {
    if (gArgs.level == 4) {
      if (!baldurApplyMux(targetPort == 2u)) {
        loanFailure("gpio30-mux");
        return false;
      }
      IOSleep(2);
    } else if (gArgs.usbPort >= 0) {
      baldurSetUsbPort(uint32_t(gArgs.usbPort));
    }
    gBaldurDwell.begin(false, nowMs());
    baldurPrepHostPhy();
    baldurSetWfiHold(true);
  }
  // Bound setup only; a normal connected session has no expiry.
  gHostDeadline = gLoan.deadline ? gLoan.deadline : nowMs() + 25000;
  traceStep(trace::kSwitch);
  const bool switched = gArgs.baldur ? baldurSwitchHost(h.sw) : hostSwitchLogged(h.sw);
  if (!switched) {
    if (gArgs.baldur) baldurSetWfiHold(false);
    loanFailure("dwc3-role-switch");
    if (h.sw.stores) gReturnSafe = hostEnd(nullptr, h.sw, true);
    return false;
  }
  if (gArgs.handoff == 6) {
    h.x = readCaps(gHal);
    if (!h.x.sane) {
      stage(-11, "the capability words are not an xHCI's");
      loanFailure("xhci-capabilities");
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = hostEnd(nullptr, h.sw, true);
      return false;
    }
    protocolLines(h.x);
    if (gArgs.probe) {
      Probe pr;
      traceStep(trace::kProbe);
      bool ok = xhciProbe(pr);
      if (pr.running) {
        const StopResult st = xhciStop(gHal, pr.x);
        note("xHCI stop before Apple's driver: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
        if (!st.ok) { if (gArgs.baldur) baldurSetWfiHold(false); loanFailure("h5-stop"); gReturnSafe = false; return false; }
        pr.running = false;
        traceStep(trace::kProbeStopped);
      }
      if (!ok) {
        loanFailure("h5-probe");
        if (gArgs.baldur) baldurSetWfiHold(false);
        gReturnSafe = hostEnd(&pr, h.sw, true);
        return false;
      }
    }
    traceStep(trace::kApple);
    const int started = nowMs() >= gHostDeadline ? 0 : appleUpBounded(gHostDeadline, h.x);
    if (started != 1) {
      loanFailure(started < 0 ? "apple-start-unconfirmed" : "apple-start");
      if (gArgs.baldur) baldurSetWfiHold(false);
      if (started < 0) { gReturnSafe = false; note("usb-a2b Apple start unconfirmed; held for boot guard"); }
      else gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    const XhciAt at = xhciAt(h.x);
    const uint64_t readyEnd = nowMs() + 1000;
    while ((gHal.rd(at.op + kOpUsbSts) & kUsbStsHalted) && nowMs() < readyEnd && nowMs() < gHostDeadline) IOSleep(10);
    bool portsPowered = h.x.maxPorts != 0;
    for (unsigned i = 1; i <= h.x.maxPorts; ++i) {
      const uint32_t port = gHal.rd(portscAt(h.x, i));
      portsPowered &= !h.x.ppc || (port & kPortPp);
      portLine(h.x, i, port, "Apple root port:");
    }
    const uint32_t cmd = gHal.rd(at.op + kOpUsbCmd), sts = gHal.rd(at.op + kOpUsbSts);
    const char *notReady = !(cmd & kUsbCmdRun) ? "apple-run" : (sts & kUsbStsHalted) ? "apple-halted" :
                          !portsPowered ? "apple-root-power" : nowMs() >= gHostDeadline ? "apple-ready-deadline" : nullptr;
    if (notReady) {
      note("usb-a2d Apple ready USBCMD %08x USBSTS %08x ports %u PPC %u powered %u", cmd, sts, h.x.maxPorts, h.x.ppc, portsPowered);
      loanFailure(notReady);
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    const AppleDmaReadback dma = appleDmaReadback(gHal, h.x);
    const char *dmaFailure = dma.failure(gDram);
    note("usb-a2d Apple DMA readable-covered %u DCBAAP %#llx ERSTBA %#llx ERDP %#llx CRCR-raw %#llx (pointer read-as-zero; not an address) [Sm8750UsbDmaReadbackA2d]",
         !dmaFailure, (unsigned long long)dma.dcbaap, (unsigned long long)dma.erstba, (unsigned long long)dma.erdp, (unsigned long long)dma.crcr);
    if (dmaFailure) {
      loanFailure(dmaFailure);
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
      return false;
    }
    traceStep(trace::kAppleUp);
    gTraceFastUntil = nowMs() + 10000;
    appleWatchBegin(h.x, h.apple);
  } else {
    h.pr = Probe();
    if (!xhciProbe(h.pr)) {
      loanFailure("h5-probe");
      if (gArgs.baldur) baldurSetWfiHold(false);
      gReturnSafe = hostEnd(&h.pr, h.sw, true);
      return false;
    }
    char ports[96];
    portsReport(h.pr, ports, sizeof ports);
    note("hand-off: host ports %s", ports);
    h.x = h.pr.x;
    const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
    for (unsigned i = 1; i <= count; ++i) h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
  }
  h.active = true;
  gLoan.started();
  if (gArgs.baldur && gArgs.handoff == 6 && gArgs.baldurPm && gBaldurPmLock) {
    IOLockLock(gBaldurPmLock);
    gBaldurPm.beginStart();
    void *ref = gBaldurPm.finishStart(true);
    IOLockUnlock(gBaldurPmLock);
    if (ref) acknowledgeSleepWakeNotification(ref);
    publishBaldurPm(gSelfService, "host-loan-up", 0, 0);
  }
  note("usb-a2b loan HOST deadline-ms %llu root-port-up", (unsigned long long)gLoan.deadline);
  h.start = nowMs();
  h.nextPoll = h.start + gArgs.period;
  h.changes = 0;
  return true;
}

// One pass of the host session's watch (every sm8750-usbhost-period ms while it lasts): our probe's ports (a line per change, a new
// USB 2 connection reset with sm8750-usbhost-reset=1), or one sample of Apple's xHCI.
void livePoll(LiveHost &h)
{
  if (gArgs.handoff == 6) {
    appleTick(h.x, h.apple);
    return;
  }
  uint32_t ports = 0;
  drainEvents(gHal, h.pr.x, h.pr.rings, &ports);
  const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(h.x, i));
    if ((v & ~kPortChangeBits) == h.last[i - 1] && !(v & kPortChangeBits)) continue;
    const uint64_t at = nowMs() - h.start;
    char what[32];
    snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    if ((v & ~kPortChangeBits) != h.last[i - 1]) {
      ++h.changes;
      portLine(h.x, i, v, what);
    }
    h.last[i - 1] = v & ~kPortChangeBits;
    if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(h.x, i) == 2) {
      const PortResetResult r = portReset(gHal, h.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "");
      h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
    } else {
      portAck(gHal, h.x, i, v);
    }
  }
}

// Device mode again: the controller halted and reset, the core back in the device role (each glue store behind its clock gate).
bool liveDown(LiveHost &h)
{
  if (!h.active) return true;
  h.active = false;
  traceStep(trace::kReturn);
  note("hand-off: host session %u ends after %llu s (%u port changes): back to device mode", h.sessions,
       (unsigned long long)((nowMs() - h.start) / 1000), h.changes);
  if (gArgs.handoff == 6) {
    appleLine("at the end", appleState(h.x));
    applePmLine("at the end");
    gReturnSafe = appleDown(h.x) && hostEnd(nullptr, h.sw, true);
  } else {
    gReturnSafe = hostEnd(&h.pr, h.sw, true);
  }
  if (gArgs.baldur) {
    baldurSetWfiHold(false);
    if (gBaldurPmLock) {
      IOLockLock(gBaldurPmLock);
      if (!gBaldurPm.sleepWanted) gBaldurPm.state = HostPmState::idle;
      IOLockUnlock(gBaldurPmLock);
    }
  }
  return gReturnSafe;
}

// ---- the published view
const char *orientationWord(unsigned o) { return o == 1 ? "normal" : o == 2 ? "reverse" : "-"; }

void publishPort(IOService *self, bool ucsiOn, const PortWitnesses &w, const PortView &v,
                 const RoleSwitch &rs, char *line, size_t size)
{
  using namespace sm8750ucsi;
  char ucsi[200];
  if (!ucsiOn) snprintf(ucsi, sizeof ucsi, "off (level 3: port notifications only)");
  else snprintf(ucsi, sizeof ucsi, "BaldurPower: %s", w.ucsiReady ? "fresh" : "waiting/stale");
  self->setProperty("sm8750-usbhost-ucsi", ucsi);
  char port[220];
  if (!v.known) snprintf(port, sizeof port, "unknown (no witness yet)");
  else if (!v.connected) snprintf(port, sizeof port, "nothing attached");
  else
    snprintf(port, sizeof port, "%s%s%s, %s, %s", w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "a partner",
             w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagUsb) ? " (USB)" : "", w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagAltMode) ? " (alt mode)" : "",
             v.vbus == 1 ? "we source VBUS" : v.vbus == 0 ? "we sink" : "power direction unknown",
             w.ucsiReady ? powerModeName(w.ucsi.powerMode) : w.panSeen ? muxName(w.pan.mux) : "-");
  self->setProperty("sm8750-usbhost-port", port);
  char orient[160];
  snprintf(orient, sizeof orient, "%s (UCSI %s, port notification %s, PMIC %s)%s", orientationWord(v.orientation),
           !w.ucsiReady ? "-" : w.ucsiVersion >= kV2_0 ? orientationWord(v.ucsiO) : "- (1.x)", orientationWord(v.panO),
           orientationWord(v.pmicO), v.orientationKnown && !v.agree ? ": the witnesses DISAGREE" : "");
  self->setProperty("sm8750-usbhost-orientation", orient);
  self->setProperty("sm8750-usbhost-role", roleName(v.role.role));
  self->setProperty("sm8750-usbhost-role-why", v.role.why);
  self->setProperty("sm8750-usbhost-vbus", v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-");
  char hand[120];
  if (!rs.enabled)
    snprintf(hand, sizeof hand, "off (sm8750-usbhost-handoff=0)%s", v.role.role == Role::host ? ": would switch to host" : "");
  else
    snprintf(hand, sizeof hand, "%s: controller %s, %u to host, %u to device, %u failed", gArgs.handoff == 6 ? "Apple's xHCI" : "our probe",
             roleName(rs.current), rs.toHost, rs.toDevice, rs.failures);
  self->setProperty("sm8750-usbhost-handoff", hand);
  snprintf(line, size, "ucsi %s | port %s | orientation %s%s | vbus %s | role %s | hand-off %s",
           !ucsiOn ? "off" : w.ucsiReady ? "shared fresh" : "shared waiting/stale",
           !v.known ? "?" : !v.connected ? "empty" : w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "connected",
           orientationWord(v.orientation), v.orientationKnown && !v.agree ? " (DISAGREE)" : "",
           v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-", roleName(v.role.role), !rs.enabled ? "off" : roleName(rs.current));
  self->setProperty("sm8750-usbhost-summary", line);
}

// Levels 3 and 4: runs for the rest of the boot.
void portManager(IOService *self)
{
  using namespace sm8750ucsi;
  const bool ucsiOn = gArgs.level == 4;
  stage(40, "port manager: BaldurPower port events and shared connector status");
  gRx.lock = IOSimpleLockAlloc();
  if (!gRx.lock) return;
  static const Sm8750PortClient portClient = {portEvent};
  const int portSlot = sm8750_port_events(&portClient, nullptr);
  note("port events: slot %d, %u seen", portSlot, sm8750_port_seen());
  const uint32_t usbLevel = bootArg("sm8750-usb", 0);
  const bool dwc3Owns = usbLevel >= 2;
  const bool muxActive = gArgs.baldur && ucsiOn;
  RoleSwitch rs, rs2;
  rs.enabled = gArgs.handoff != 0;
  rs.debounceMs = gArgs.debounce;
  rs2.enabled = rs.enabled;
  rs2.debounceMs = rs.debounceMs;
  PortWitnesses w, w2;
  PortView v, v2;
  PortSession session, session2;
  bool ready = false, ready2 = false;
  uint32_t panLogged = 0;
  uint8_t lastPan[3] = {0xff, 0xff, 0xff};
  char line[400], lastLine[400] = "";
  if (gArgs.handoff == 6) {
    // Resolve the real library closure while CDC still runs. A missing class
    // must never consume a controller loan or erase its own failure evidence.
    if (!controllerClassPresent()) { stage(-40, "A2 class unavailable before release"); return; }
  }
  if (ucsiOn) sm8750_usbc_wake_attach(usbcWake, nullptr);
  if (gArgs.handoff && bootArg("sm8750-usbhost-test-loan", 0)) registerLoanSysctl();
  if (muxActive) {
    gMuxPolicy = gArgs.usbPort == 0 ? uint32_t(MuxPolicy::BottomOnly) :
                 gArgs.usbPort == 1 ? uint32_t(MuxPolicy::SidePrefer) : uint32_t(MuxPolicy::Auto);
    gSideDeviceEnabled = (gArgs.usbPort == 0) ? 0u : (bootArg("baldur-usb-side-device", 1u) != 0 ? 1u : 0u);
    bool rdOk = false;
    const bool hwHigh = readHsMuxHigh(BaldurTlmmHal{}, kBaldurMuxGpio, &rdOk);
    gMuxHigh = rdOk ? hwHigh : (gArgs.usbPort == 1);
    gActiveDevicePort = gMuxHigh ? 2u : 1u;
    gBaldurUsbPort = gMuxHigh ? 1u : 0u;
    gMuxRouteUnconfirmed = !rdOk;
    if (rs.enabled) registerMuxSysctls();
  }
  Sm8750UsbcObservation previous = {}, previous2 = {};
  struct LoggedUcsi {
    bool seen = false;
    bool fresh = false;
    uint8_t owned = 0, ready = 0, connector = 0;
    uint32_t generation = 0;
    bool connected = false, provider = false;
    uint8_t partnerType = 0;
  };
  LoggedUcsi logged1 = {}, logged2 = {};
  MuxPortLatch latch1, latch2;
  MuxDecision muxDec = {};
  SideDeviceGate sideDevGate;
  bool muxResyncPending = false;
  if (gArgs.uor) note("ucsi: SET_UOR disabled: Sm8750Power owns the mailbox");
  stage(41, "port manager: running (event-driven)");
  bool first = true;   // the properties from the start ("waiting for Sm8750Power's DSP channel")
  bool prevPmSleepWanted = false;
  for (;;) {
    const uint32_t seen = gPortWake.now();
    const uint64_t now = nowMs();
    bool viewDirty = first;
    first = false;
    // Messages from the relay.
    RelayMessage msg;
    while (rxPop(msg)) {
      const PortNotification p = decodePort(msg.data, msg.length);
      if (!p.ok || p.port != 0) continue;
      w.panSeen = true;
      w.pan = p;
      viewDirty = true;
      if ((p.orientation != lastPan[0] || p.mux != lastPan[1] || uint8_t(p.svid) != lastPan[2]) || panLogged < 4) {
        panLogged++;
        note("port: notification: port %u, orientation %u (%s), mux %u (%s), SVID %#06x%s, %u bytes", p.port, p.orientation,
             portOrientation(p.orientation) == 0 ? "normal" : portOrientation(p.orientation) == 1 ? "reverse" : "none", p.mux, muxName(p.mux),
             p.svid, p.svid == kSvidDp ? " (DisplayPort: B8)" : "", msg.length);
        lastPan[0] = p.orientation;
        lastPan[1] = p.mux;
        lastPan[2] = uint8_t(p.svid);
      }
    }
    if (ucsiOn) {
      Sm8750UsbcObservation observed = {}, observed2 = {};
      sm8750_usbc_observation(&observed);
      if (muxActive) sm8750_usbc_observation_other(&observed2);
      auto handleObs = [&](const Sm8750UsbcObservation &obs, PortWitnesses &pw, Sm8750UsbcObservation &prevObs, bool &rdy,
                           LoggedUcsi &logState, const char *label) {
        const bool fresh = muxActive ? observePortAny(pw, obs, now) : observePort(pw, obs, now);
        if (fresh != rdy || obs.generation != prevObs.generation || obs.seq != prevObs.seq) {
          if (obs.generation != prevObs.generation) pw.panSeen = false;
          rdy = fresh;
          viewDirty = true;
          const bool linkChanged = !logState.seen || obs.owned != logState.owned || obs.ready != logState.ready ||
                                   obs.generation != logState.generation || obs.connector != logState.connector;
          const bool transientStaleBlink = !fresh && logState.seen && logState.fresh && !linkChanged && obs.seq == prevObs.seq;
          const bool roleChanged = fresh && (!logState.fresh || pw.ucsi.connected != logState.connected ||
                                             pw.ucsi.provider != logState.provider || pw.ucsi.partnerType != logState.partnerType);
          const bool meaningfulStale = !fresh && !transientStaleBlink && (linkChanged || logState.fresh);
          if (linkChanged || roleChanged || meaningfulStale) {
            note("usb-a2c UCSI %s shared fresh %u owned %u ready %u gen %u seq %u connector %u connected %u provider %u partner %u [Sm8750UsbUcsiSharedA2c]",
                 label, fresh, obs.owned, obs.ready, obs.generation, obs.seq, obs.connector,
                 pw.ucsi.connected, pw.ucsi.provider, pw.ucsi.partnerType);
            logState.seen = true;
            logState.fresh = fresh;
            logState.owned = obs.owned;
            logState.ready = obs.ready;
            logState.connector = obs.connector;
            logState.generation = obs.generation;
            logState.connected = pw.ucsi.connected;
            logState.provider = pw.ucsi.provider;
            logState.partnerType = pw.ucsi.partnerType;
          }
        }
        prevObs = obs;
      };
      if (!muxActive) {
        handleObs(observed, w, previous, ready, logged1, "port1");
      } else {
        const Sm8750UsbcObservation &o1 = (observed2.connector == 1) ? observed2 : observed;
        const Sm8750UsbcObservation &o2 = (observed.connector == 2) ? observed : observed2;
        handleObs(o1, w, previous, ready, logged1, "port1");
        handleObs(o2, w2, previous2, ready2, logged2, "port2");
      }
    }
    if (viewDirty) {
      const PortView nv = portView(w);
      if (nv.role.role != v.role.role || nv.connected != v.connected || nv.known != v.known)
        note("role: %s: %s%s", roleName(nv.role.role), nv.role.why,
             !rs.enabled && nv.role.role == Role::host ? " (would switch to host: sm8750-usbhost-handoff=0)" : "");
      v = nv;
      if (muxActive) v2 = portView(w2);
      publishPort(self, ucsiOn, w, v, rs, line, sizeof line);
      if (strcmp(line, lastLine)) {
        note("port: %s", line);
        strlcpy(lastLine, line, sizeof lastLine);
      }
    }
    // The switch and the loan act on the session's view (PortSession): a status in flight leaves it, a confirmed detach ends the
    // connection.
    uint32_t presence = 0, presence2 = 0;
    const bool published = ucsiOn && baldurpower::UsbcPresence::read(&presence, 1);
    const bool detached = session.follow(ready, v, published ? &presence : nullptr);
    if (detached) {
      rs.detached(now);
      note("USB-C detach %u (UCSI)%s", session.detaches, (gLive.active && (!muxActive || gActiveHostPort == 1)) ? ": the host session ends" : "");
    }
    const bool connected = session.connected && !detached;
    bool detached2 = false, connected2 = false;
    if (muxActive) {
      const bool published2 = baldurpower::UsbcPresence::read(&presence2, 2);
      const uint32_t rawPres2 = published2 ? presence2 : sm8750_usbc_other_presence();
      detached2 = session2.follow(ready2, v2, (published2 || rawPres2) ? &rawPres2 : nullptr);
      if (detached2) {
        rs2.detached(now);
        note("USB-C port2 detach %u (UCSI)%s", session2.detaches, (gLive.active && gActiveHostPort == 2) ? ": the host session ends" : "");
      }
      connected2 = session2.connected && !detached2;
    }
    if (muxActive) {
      const ConnectorStatus *latched1 = latch1.follow(ready ? &w.ucsi : nullptr, connected, detached);
      const ConnectorStatus *latched2 = latch2.follow(ready2 ? &w2.ucsi : nullptr, connected2, detached2);
      uint32_t vidPid = 0;
      const bool p1Enum = (!gLive.active && gActiveDevicePort == 1 && baldurGadgetLinkActive()) ||
                          (gLive.active && gActiveHostPort == 1 && usbDevices(&vidPid) != 0);
      const bool p2Enum = (!gLive.active && gActiveDevicePort == 2 && baldurGadgetLinkActive()) ||
                          (gLive.active && gActiveHostPort == 2 && usbDevices(&vidPid) != 0);
      const MuxPortSnapshot snap1 = snapshotFromUcsi(latched1, session.host, connected, p1Enum);
      const MuxPortSnapshot snap2 = snapshotFromUcsi(latched2, session2.host, connected2, p2Enum);
      const MuxPolicy policy = muxPolicyFromCode(__atomic_load_n(&gMuxPolicy, __ATOMIC_ACQUIRE));
      const bool allowSideDev = __atomic_load_n(&gSideDeviceEnabled, __ATOMIC_ACQUIRE) != 0;
      const MuxDecision newMux = decideMuxTarget(policy, true, snap1, snap2, false, allowSideDev);
      if (newMux.port != muxDec.port || newMux.wantHost != muxDec.wantHost || viewDirty) {
        if (newMux.port != muxDec.port || newMux.wantHost != muxDec.wantHost)
          note("hs-mux: target port %u %s (%s)", newMux.port, newMux.wantHost ? "host" : "device", newMux.why);
        muxDec = newMux;
        self->setProperty("sm8750-usbhost-mux-available", true);
        self->setProperty("sm8750-usbhost-mux-policy", muxPolicyName(policy));
        self->setProperty("sm8750-usbhost-mux-policy-code", uint64_t(policy), 32);
        self->setProperty("sm8750-usbhost-mux-port", uint64_t(gActiveHostPort ? gActiveHostPort : gActiveDevicePort), 32);
        self->setProperty("sm8750-usbhost-device-port", uint64_t(gActiveDevicePort), 32);
        self->setProperty("sm8750-usbhost-mux-gpio30", uint64_t(gMuxHigh ? 1u : 0u), 32);
        self->setProperty("sm8750-usbhost-mux-why", muxDec.why);
        char p2buf[160];
        if (!v2.known) snprintf(p2buf, sizeof p2buf, "unknown");
        else if (!v2.connected) snprintf(p2buf, sizeof p2buf, "empty");
        else snprintf(p2buf, sizeof p2buf, "%s, %s, %s",
                      ready2 ? partnerTypeName(w2.ucsi.partnerType) : "partner",
                      v2.vbus == 1 ? "source" : "sink",
                      ready2 ? powerModeName(w2.ucsi.powerMode) : "-");
        self->setProperty("sm8750-usbhost-port2", p2buf);
      }
    }
    // A diagnostic request is allowed once only after CDC + ssh baseline;
    // it does not claim to have negotiated VBUS or a Type-C host partner.
    bool pmSleepWanted = false;
    if (gBaldurPmLock) {
      IOLockLock(gBaldurPmLock);
      const HostPmStep pmStep = gBaldurPm.nextStep();
      pmSleepWanted = gBaldurPm.sleepWanted;
      IOLockUnlock(gBaldurPmLock);
      if (prevPmSleepWanted && !pmSleepWanted && muxActive) {
        muxResyncPending = true;
      }
      prevPmSleepWanted = pmSleepWanted;
      if (pmStep == HostPmStep::teardown) {
        if (gLive.active) {
          const uint64_t t0 = nowMs();
          note("baldur pm (dual-role): system will sleep -> returning controller to Sm8750Dwc3");
          const bool stopped = liveDown(gLive);
          const uint8_t restoreDevPort = (gArgs.usbPort == 1) ? 2u : 1u;
          if (muxActive) (void)baldurApplyMux(restoreDevPort == 2u);
          gActiveHostPort = 0;
          const bool reclaimed = stopped && baldurReclaimToDevice(restoreDevPort);
          const uint64_t downMs = nowMs() - t0;
          gLoan.returned(stopped, stopped, reclaimed);
          if (reclaimed) {
            gLoan.disconnected();
            gTrace.end();
          }
          rs.done(SwitchAction::toDevice, reclaimed);
          rs2.done(SwitchAction::toDevice, reclaimed);
          IOLockLock(gBaldurPmLock);
          void *ref = gBaldurPm.finishTeardown(stopped && reclaimed, downMs, gNub == nullptr);
          IOLockUnlock(gBaldurPmLock);
          publishBaldurPm(self, reclaimed ? "asleep" : "teardown-warn", 0, 0);
          if (ref) acknowledgeSleepWakeNotification(ref);
        } else {
          // Host session already tore down between onWillSleep() and portManager(): finish state
          // transition and acknowledge IOPM immediately so sleep never hangs or wedges in sleeping.
          IOLockLock(gBaldurPmLock);
          void *ref = gBaldurPm.finishTeardown(true, 0, gNub == nullptr);
          IOLockUnlock(gBaldurPmLock);
          publishBaldurPm(self, "asleep", 0, 0);
          if (ref) acknowledgeSleepWakeNotification(ref);
        }
      } else if (pmStep == HostPmStep::restore) {
        muxResyncPending = muxActive;
        IOLockLock(gBaldurPmLock);
        void *ref = gBaldurPm.finishRestore(true, 0, false);
        gBaldurPm.state = HostPmState::idle;
        IOLockUnlock(gBaldurPmLock);
        if (ref) acknowledgeSleepWakeNotification(ref);
        publishBaldurPm(self, "woke-idle", 0, 0);
      }
    }
    bool diagnostic = __atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE) == 1;
    SwitchAction a = SwitchAction::none, a2 = SwitchAction::none;
    if (!muxActive) {
      a = rs.step(session.host ? Role::host : Role::device, connected, now);
    } else {
      const Role want1 = (muxDec.wantHost && muxDec.port == 1) ? (session.host ? Role::host : Role::device) : Role::device;
      const Role want2 = (muxDec.wantHost && muxDec.port == 2) ? (session2.host ? Role::host : Role::device) : Role::device;
      a = rs.step(want1, connected, now);
      a2 = rs2.step(want2, connected2, now);
    }
    if (bootArg("sm8750-usbhost-test-loan", 0)) a = a2 = SwitchAction::none;
    if (diagnostic && ready && w.ucsiReady && gLoan.phase == LoanPhase::idle && nowMs() >= __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE)) a = SwitchAction::toHost;
    bool present = false;
    LoanEnd ended = LoanEnd::none;
    if (gLive.active) {
      for (unsigned i = 1; i <= gLive.x.maxPorts; ++i) present |= (gHal.rd(portscAt(gLive.x, i)) & kPortCcs) != 0;
      const bool activeConn = (muxActive && gActiveHostPort == 2) ? connected2 : connected;
      const bool activeHost = (muxActive && gActiveHostPort == 2) ? session2.host : session.host;
      ended = gLoan.end(nowMs(), activeConn, activeHost, present);
      if (ended != LoanEnd::none) {
        gLoanEndReason = loanEndName(ended);
        note("usb-a2b loan END reason %s present %u", gLoanEndReason, present);
        if (muxActive && gActiveHostPort == 2) a2 = SwitchAction::toDevice;
        else a = SwitchAction::toDevice;
      } else if (gLoan.diagnostic) {
        a = a2 = SwitchAction::none;
      }
    }
    if (gArgs.roleOverride == 1) {
      a = gLive.active ? SwitchAction::toDevice : SwitchAction::none;
      a2 = SwitchAction::none;
    } else if (gArgs.roleOverride == 2 && !pmSleepWanted) {
      if (!gLive.active && rs.enabled && dwc3Owns) a = SwitchAction::toHost;
      else if (gLive.active) a = a2 = SwitchAction::none;
    }
    if (pmSleepWanted) {
      if (a == SwitchAction::toHost) a = SwitchAction::none;
      if (a2 == SwitchAction::toHost) a2 = SwitchAction::none;
    }
    const bool wantToDevice = (a == SwitchAction::toDevice || a2 == SwitchAction::toDevice) && gLoan.returning();
    const bool wantToHost = !wantToDevice && !gLive.active && (a == SwitchAction::toHost || a2 == SwitchAction::toHost);
    uint64_t devDue = 0;
    if (wantToHost) {
      const uint8_t targetPort = (muxActive && a2 == SwitchAction::toHost && muxDec.port == 2) ? 2u : 1u;
      RoleSwitch &activeRs = (targetPort == 2u) ? rs2 : rs;
      const PortView &activeV = (targetPort == 2u) ? v2 : v;
      if (!dwc3Owns || !sharedDomain(diagnostic)) {
        activeRs.defer(nowMs() + 2000);
      } else if (gLoan.begin(nowMs(), gArgs.diagnosticSeconds <= 3600 ? gArgs.diagnosticSeconds * 1000 : 0, diagnostic)) {
        sideDevGate.reset();
        note("usb-a2b loan BEGIN port %u budget-s %u diagnostic %u VBUS-witness %d", targetPort,
             diagnostic ? gArgs.diagnosticSeconds : 0, diagnostic, activeV.vbus);
        __atomic_store_n(&gLoanRequest, 2u, __ATOMIC_RELEASE);
        traceBegin(activeV.vbus, diagnostic);
        traceStep(trace::kRelease);
        uint32_t st = dwc3Ask(sm8750usb::kAskRelease, 2000);
        // Not done in time: cancelled. A release the USB thread already took is waited out, and a released controller is lent
        // (or reclaimed below when the start fails), never left parked.
        if (st == sm8750usb::kHoDevice || st == sm8750usb::kHoReleasing) st = dwc3Ask(sm8750usb::kAskCancel, 5000);
        const bool free = sm8750usb::handoffCoreFree(true, st);
        note("hand-off: release: %s", sm8750usb::handoffStateName(st));
        gLoanFailure = "none";
        if (!free) loanFailure("gadget-release");
        else traceStep(trace::kReleased);
        const bool ok = free && liveUp(gLive, targetPort);
        if (ok) {
          gActiveHostPort = targetPort;
          gDeviceReclaimPending = false;
        } else {
          gLoan.returning();
          gActiveHostPort = 0;
          const uint8_t restoreDevPort = (gArgs.usbPort == 1) ? 2u : 1u;
          if (free && muxActive) (void)baldurApplyMux(restoreDevPort == 2u);
          bool reclaimed = st == sm8750usb::kHoDevice;
          if ((free && gReturnSafe) || st == sm8750usb::kHoUnsafe) {
            reclaimed = baldurReclaimToDevice(restoreDevPort);
          }
          gLoan.returned(gReturnSafe, gReturnSafe, reclaimed);
          if (gLoan.phase == LoanPhase::device) gTrace.end();
          note("usb-a2b loan FAILED return %s step=%s", gLoan.phase == LoanPhase::device ? "device" : "HELD for boot guard", gLoanFailure);
          publishLoan(self, gLoan.phase == LoanPhase::device ? "device after a failed start" : "held for the boot guard");
        }
        activeRs.done(SwitchAction::toHost, ok);
      } else {
        activeRs.defer(nowMs() + 2000);
      }
    } else if (wantToDevice) {
      const bool stopped = liveDown(gLive);
      const uint8_t restoreDevPort = (gArgs.usbPort == 1) ? 2u : 1u;
      if (muxActive) {
        (void)baldurApplyMux(restoreDevPort == 2u);
        IOSleep(2);
      }
      gActiveHostPort = 0;
      const bool reclaimed = stopped && baldurReclaimToDevice(restoreDevPort);
      gLoan.returned(stopped, stopped, reclaimed);
      if (reclaimed) gTrace.end();
      if (a == SwitchAction::toDevice) rs.done(SwitchAction::toDevice, reclaimed);
      if (a2 == SwitchAction::toDevice) rs2.done(SwitchAction::toDevice, reclaimed);
      if (loanEndBars(ended)) {
        if (a2 == SwitchAction::toDevice) rs2.failedThisConnection = true;
        else rs.failedThisConnection = true;
      }
      note("usb-a2b loan RETURN %s domain-pinned %u device-port %u", reclaimed ? "device" : "FAILED held for boot guard",
           sharedDomain(false), gActiveDevicePort);
      publishLoan(self, reclaimed ? "device" : "held for the boot guard");
    } else if (muxActive && !gLive.active && !pmSleepWanted && dwc3Owns && rs.enabled && !muxDec.wantHost) {
      if (muxResyncPending) {
        muxResyncPending = false;
        bool rdOk = false;
        const bool hwHigh = readHsMuxHigh(BaldurTlmmHal{}, kBaldurMuxGpio, &rdOk);
        if (rdOk) {
          gMuxHigh = hwHigh;
          gBaldurUsbPort = hwHigh ? 1u : 0u;
          gActiveDevicePort = hwHigh ? 2u : 1u;
          gMuxRouteUnconfirmed = false;
          dwc3SetDevicePort(gActiveDevicePort);
        } else {
          gMuxRouteUnconfirmed = true;
        }
      }
      if (shouldRetryDeviceMuxSwitch(gActiveDevicePort, muxDec.port, gMuxHigh, gMuxRouteUnconfirmed)) {
        if (sideDevGate.ready(gActiveDevicePort, muxDec.port, now, devDue, detached2)) {
          if (!switchDevicePort(self, muxDec.port)) devDue = nowMs() + 1000;
        }
      } else {
        sideDevGate.reset();
        const bool liveReturned = (gLoan.phase == LoanPhase::idle || gLoan.phase == LoanPhase::device);
        if (shouldRetryDeviceReclaim(gDeviceReclaimPending, detached, detached2, liveReturned)) {
          const bool reclaimed = baldurReclaimToDevice(gActiveDevicePort);
          note("the controller asked back again (port %u): %s", gActiveDevicePort, reclaimed ? "device" : "no role");
          if (!reclaimed) devDue = nowMs() + 1000;
        }
      }
    } else {
      sideDevGate.reset();
    }
    const bool anyConnected = connected || (muxActive && connected2);
    if (!anyConnected && !diagnostic) gLoan.disconnected();   // after a return: a detach's own pass frees the next connection
    if (gLive.active && nowMs() >= gLive.nextPoll) {
      livePoll(gLive);
      gLive.nextPoll = nowMs() + gArgs.period;
    }
    const bool fast = gLive.active && nowMs() < gTraceFastUntil && (gTrace.step & trace::kStepMask) < trace::kDevice;
    if (fast) traceSample(gLive.x);
    // Sleep until woken or the next deadline (none: no timer at all).
    uint64_t deadline = 0;
    const auto earliest = [&deadline](uint64_t t) { if (t && (!deadline || t < deadline)) deadline = t; };
    earliest(muxActive ? muxDec.deadline(rs, rs2) : rs.deadline());
    earliest(devDue);
    if (gLive.active) { earliest(gLive.nextPoll); earliest(gLoan.deadline); }
    if (fast) earliest(nowMs() + 20);
    if (diagnostic && gLoan.phase == LoanPhase::idle) {
      const uint64_t at = __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE);
      earliest(at > nowMs() ? at : nowMs() + 2000);
    }
    portWait(seen, deadline);
  }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class Sm8750UsbHost : public IOService {
  OSDeclareDefaultStructors(Sm8750UsbHost)
  IONotifier *fSleepNotifier = nullptr;
  void run();
  static void thread(void *self, wait_result_t);
  static IOReturn sleepWakeEntry(void *target, void *refCon, UInt32 messageType, IOService *provider, void *messageArgument,
                                 vm_size_t argSize);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
};

OSDefineMetaClassAndStructors(Sm8750UsbHost, IOService)

IOReturn Sm8750UsbHost::sleepWakeEntry(void *, void *, UInt32 messageType, IOService *, void *messageArgument, vm_size_t)
{
  if (!gBaldurPmLock) return kIOReturnSuccess;
  auto *pmNote = static_cast<IOPowerStateChangeNotification *>(messageArgument);
  HostPmCallbackAction act;
  switch (messageType) {
    case kIOMessageSystemWillSleep:
    case kIOMessageSystemWillPowerOff:
    case kIOMessageSystemWillRestart: {
      IOLockLock(gBaldurPmLock);
      act = gBaldurPm.onWillSleep(pmNote ? pmNote->powerRef : nullptr);
      IOLockUnlock(gBaldurPmLock);
      if (act.needAck && pmNote) pmNote->returnValue = BaldurHostSleep::kSleepAckUs;
      break;
    }
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn: {
      IOLockLock(gBaldurPmLock);
      act = gBaldurPm.onWake();
      IOLockUnlock(gBaldurPmLock);
      break;
    }
    default:
      return kIOReturnSuccess;
  }
  if (act.staleRef) acknowledgeSleepWakeNotification(act.staleRef);
  if (act.kickWorker) {
    gBaldurPmWake.kick();
    gPortWake.kick();
  }
  return kIOReturnSuccess;
}

// The platform's halt/restart and panic actions (IOPlatformActions.cpp; the property's number is the priority): an orderly halt or
// restart, or a panic, during a loan is marked in the trace before the reset, so the next boot tells them from a reset of its own.
// macOS runs the halt/restart actions at the shutdown's paging-off stage and again at the restart (IOPMrootDomain.cpp,
// handlePlatformHaltRestart); the panic actions only from the panic flow (IOPlatformExpert.cpp, PEHaltRestartInternal's panic
// types), and a restart that a panic began skips the halt actions, so both bits set is a panic after an orderly restart began.
IOReturn Sm8750UsbHost::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                            void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo(kPanicAction)) {
    __atomic_store_n(&gTrace.write.panicking, true, __ATOMIC_RELEASE);
    gTrace.mark(trace::kPanicked);
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo(kHaltRestartAction)) {
    gTrace.mark(trace::kHalted);
    if (gArgs.baldur && gMuxHigh) (void)baldurApplyMux(false);
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

IOService *Sm8750UsbHost::probe(IOService *provider, SInt32 *score)
{
  readArgs(provider);
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool Sm8750UsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: board=%s usb-port=%d role=%u sm8750-usbhost=%u handoff=%u delay=%u xhci=%u qmp=%u spmi=%u watch=%u period=%u (DWC3 %#llx, QMP %#llx)",
       gArgs.baldur ? "baldur(SM8850)" : "piano(SM8750)", gArgs.usbPort, gArgs.roleOverride,
       gArgs.level, gArgs.handoff, gArgs.delay, gArgs.xhci, gArgs.qmp, gArgs.spmi, gArgs.watch, gArgs.period, (unsigned long long)kXhci,
       (unsigned long long)kQmp);
  const uint32_t asked = gArgs.level;
  gArgs.level = runLevel(asked);
  if (gArgs.level != asked)
    note("sm8750-usbhost=%u: levels 1 to 6 exist (docs/drivers/usb-host.md section 8); running 2", asked);
  const uint32_t usb = bootArg("sm8750-usb", 0);
  if (gArgs.level >= 5 && usb >= 2) {
    note("Standalone host mode refused while Sm8750Dwc3 owns the controller");
    gArgs.level = 1;
  }
  // Levels 3/4: the port manager. The switch needs the controller: free (sm8750-usb < 2) or Sm8750Dwc3's hand-off (sm8750-usb-handoff=1).
  if ((gArgs.level == 3 || gArgs.level == 4) && gArgs.handoff && usb >= 2 && !bootArg("sm8750-usb-handoff", 0)) {
    note("sm8750-usbhost-handoff=%u refused: Sm8750Dwc3 owns the controller (sm8750-usb=%u) without sm8750-usb-handoff=1: the decision only",
         gArgs.handoff, usb);
    gArgs.handoff = 0;
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    note("level %u: BaldurPower owns UCSI; handoff %u", gArgs.level, gArgs.handoff);
    if (gArgs.handoff && usb >= 2) {
      note("usb-a2b shared domain: Sm8750Dwc3 is the sole initializer; borrower waits for ready");
      if (gArgs.smmu != 2) { note("usb-a2b loan refused: requires shared S1"); gArgs.handoff = 0; }
      // SPI 133: the nub takes it at Apple's first registration unless Sm8750Dwc3 has it (sm8750-usb-irq=1), then it polls.
    } else if (gArgs.handoff && gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank" : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: the role switch is off");
        gArgs.handoff = 0;
      }
    }
  } else if (gArgs.level <= 2) {
    note("level %u: loads only, nothing written (the SPMI observer's read command is the only store)", gArgs.level);
  } else {
    note("level %u: %s; back=%u csr=%u utmi=%u reset=%u smmu=%u slots=%u%s", gArgs.level,
         gArgs.level == 5 ? "host mode with our own xHCI probe (writes the core, its glue and the xHCI; polled)"
                          : gArgs.a2 ? "host mode with our Sm8750XhciHost on Sm8750UsbHostNub (path A2: three overrides of the "
                                       "collection's AppleUSBXHCI)"
                                     : "host mode with Apple's AppleUSBXHCI on Sm8750UsbHostNub (path A1: no subclass)",
         gArgs.back, gArgs.csr, gArgs.utmi, gArgs.reset, gArgs.smmu, gArgs.slots, gArgs.level == 6 ? "" : "");
    if (gArgs.level == 6)
      note("level 6: attach=%u irq=%u probe=%u a2=%u (%s)", gArgs.attach, gArgs.irq, gArgs.probe, gArgs.a2,
           gArgs.a2 ? "our own subclass: slot 292 power on, slot 419 read64 low-high, slot 421 write64 high-low"
                    : "Apple's class itself, whose 64-bit write reaches a 4-byte helper in this collection");
    if (gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank" : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: host mode not tried (sm8750-usbhost-smmu=0 leaves the SMMU as the firmware left it)");
        gArgs.level = 1;
      }
    } else {
      note("smmu: stream %#x left as the firmware left it (sm8750-usbhost-smmu=0)", sm8750hw::kUsbStream);
    }
  }
  if (gArgs.smmu == 2 && (!gArgs.baldur || gArgs.handoff)) smmudram::collectXnu(gDram);
  gSelfService = this;
  setProperty("sm8750-usbhost", gArgs.level, 32);
  if (gArgs.level == 3 || gArgs.level == 4) {
    setProperty(kPanicAction, 1000, 32);
    setProperty(kHaltRestartAction, 1000, 32);
    if (gArgs.baldur && gArgs.handoff == 6 && gArgs.baldurPm) {
      gBaldurPmLock = IOLockAlloc();
      if (gBaldurPmLock) {
        fSleepNotifier = registerSleepWakeInterest(&Sm8750UsbHost::sleepWakeEntry, this);
        if (!fSleepNotifier) {
          IOLockFree(gBaldurPmLock);
          gBaldurPmLock = nullptr;
        }
      }
      note("baldur pm (dual-role): sleep/wake recovery %s (baldur-usbhost-pm=%u)",
           fSleepNotifier ? "armed" : "unavailable", gArgs.baldurPm);
      publishBaldurPm(this, fSleepNotifier ? "armed-dual-role" : "unavailable", 0, 0);
    }
    registerService();   // installs the two actions; the status item finds the published trace by matching
  } else if (gArgs.baldur && gArgs.level >= 5) {
    if (gArgs.level == 6 && !gArgs.back && gArgs.baldurPm) {
      gBaldurPmLock = IOLockAlloc();
      if (gBaldurPmLock) {
        fSleepNotifier = registerSleepWakeInterest(&Sm8750UsbHost::sleepWakeEntry, this);
        if (!fSleepNotifier) {
          IOLockFree(gBaldurPmLock);
          gBaldurPmLock = nullptr;
        }
      }
      note("baldur pm: sleep/wake recovery %s (baldur-usbhost-pm=%u)",
           fSleepNotifier ? "armed (teardown on WillSleep, restore on HasPoweredOn)" : "unavailable", gArgs.baldurPm);
      publishBaldurPm(this, fSleepNotifier ? "armed" : "unavailable", 0, 0);
    } else if (gArgs.level == 6 && !gArgs.back) {
      setProperty("sm8750-usbhost-pm", "disabled (baldur-usbhost-pm=0)");
    }
    registerService();
  }
  thread_t t = nullptr;
  if (kernel_thread_start(&Sm8750UsbHost::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

void Sm8750UsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "sm8750-usbhost");
  static_cast<Sm8750UsbHost *>(self)->run();
}

void Sm8750UsbHost::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.level == 3 || gArgs.level == 4) traceBoot(this);
  stage(1, "Type-C: the PMIC's Type-C block and the eUSB2 repeater over SPMI (read only)");
  if (gArgs.spmi) gSpmi.up = spmiUp();
  else note("spmi: skipped (sm8750-usbhost-spmi=0%s)", bootArg("sm8750-power", 0) ? ", the default with sm8750-power set" : "");
  Typec t = readTypec();
  TypecView v = decodeTypec(t);
  reportTypec(t, v);
  reportRepeater();

  note("SBU mux: %s at i2c%u address %#x", baldurusb::muxName, baldurusb::muxBus, baldurusb::muxAddress);

  stage(3, "GCC: the USB power domains and clocks (read only)");
  Clocks c = surveyClocks(load, gArgs.baldur != 0);
  reportClocks(c);

  stage(4, "DWC3: role, PHY and glue words; xHCI capability words (only if powered and clocked)");
  Core k = surveyCore(c, load);
  reportCore(k);
  const Xhci x = surveyXhci(c, k, gArgs.xhci, load);
  reportXhci(x);

  stage(5, "QMP combo PHY: the Type-C mux and PCS words (only if powered and clocked)");
  Qmp q = surveyQmp(c, gArgs.qmp != 0, load);
  reportQmp(q, c);

  const Orientation o = orientation(v, q);
  note("orientation: PMIC %s, PHY %s: %s", orientationName(o.pmic), orientationName(o.qmp),
       !o.known ? "no cable (nothing to compare)" : o.agree ? "the witnesses agree" : "the witnesses DISAGREE");
  RoleInput in;
  in.typecValid = t.ok;
  in.typec = v;
  const RoleDecision r = decideRole(in);
  note("role: the policy would choose %s: %s (%s)", roleName(r.role), r.why,
       gArgs.level >= 5 ? "levels 5 and 6 take the host role whatever the cable says" : "level 1 changes nothing");
  char line[240];
  summary(v, t.ok, c, k, q, r, line, sizeof line);
  setProperty("sm8750-usbhost-survey", line);
  note("summary: %s", line);
  {   // the SPMI lock every kext shares (Sm8750Spmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    sm8750spmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }

  if (gArgs.level == 5 || gArgs.level == 6) {
    char host[200];
    hostSession(host, sizeof host);
    setProperty("sm8750-usbhost-host", host);
    note("host summary: %s", host);
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    unmapRegion(gCore);   // the SPMI windows: the port manager reads no PMIC register
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    portManager(this);    // the rest of the boot (returns only when the relay refused us)
  }

  if (gArgs.level == 2 && gArgs.watch) {
    stage(6, "watch: the port, the orientation line, the core's role and the PHY's mux, re-read (read only)");
    const uint64_t start = nowMs(), end = start + uint64_t(gArgs.watch) * 1000;
    unsigned changes = 0, samples = 0;
    char last[240];
    strlcpy(last, line, sizeof last);
    while (nowMs() < end) {
      IOSleep(gArgs.period);
      t = readTypec();
      v = decodeTypec(t);
      c = surveyClocks(load, gArgs.baldur != 0);
      k = surveyCore(c, load);
      q = surveyQmp(c, gArgs.qmp != 0, load);
      in.typecValid = t.ok;
      in.typec = v;
      summary(v, t.ok, c, k, q, decideRole(in), line, sizeof line);
      ++samples;
      if (strcmp(line, last) != 0) {
        ++changes;
        const uint64_t at = nowMs() - start;
        note("change +%llu.%01llu s: %s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100), line);
        if (t.ok) note("change: Type-C snk %02x src %02x misc %02x sm_status %02x mode %02x", t.snk, t.src, t.misc, t.smStatus, t.mode);
        strlcpy(last, line, sizeof last);
      }
    }
    note("watch done: %u samples, %u changes in %u s", samples, changes, gArgs.watch);
  }
  stage(7, "done");
  note("done: %llu MMIO loads, %llu MMIO stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  unmapAll();
  unmapRegion(gCore);
  unmapRegion(gCnfg);
  unmapRegion(gObsv);
}
