// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// Legacy SM8750 board parameters retained for host test compatibility;
// SM8850 (kaanapali / Lenovo Legion Tab Y700 5th Gen TB-323FU "baldur")
// parameters verified directly against boards/baldur/live-fdt.dtb and
// tb323fu-linux baldur-{thermal,skin-thermal,adc}.dtsi.
#pragma once
#include <stdint.h>
namespace baldur {
// Sensors 1..passiveLast carry the controller's passive zones (legacy SM8750 layout).
struct Controller { uint32_t tm; unsigned count, passiveLast; };
constexpr Controller tsens[] = {{0xc228000,15,12},{0xc229000,7,4},{0xc22a000,16,8},{0xc22b000,9,0}};
// Trips in millidegrees (legacy SM8750 defaults).
struct Trip { int milliC, hystMilliC; };
constexpr Trip tsensHot{120000, 5000}, cpuPassive{118000, 8000}, gpuPassive{105000, 5000};
constexpr Trip xoPassive0{88000, 8000}, xoPassive1{90000, 10000}, xoHot{100000, 0};
constexpr int criticalMilliC = 125000;
constexpr unsigned cpuPollMs = 250, gpuPollMs = 4, xoPollMs = 5000;
constexpr unsigned xoGpuLowerState = 5;

// Verified SM8850 (kaanapali / TB-323FU baldur) hardware facts from boards/baldur/live-fdt.dtb:
//   7 TSENS-v2 controllers, 55 sensors total (0-indexed; sensor 0 IS a real CPU/GPU sensor!).
namespace sm8850 {
struct TsensCtrl {
  uint32_t tm;           // TM register base (reg[0], size 0x1ff; TM_STATUS at +0xa0 + 4*s)
  uint8_t count;         // #qcom,sensors
  uint8_t passiveFirst;  // first passive sensor index (inclusive); passiveFirst > passiveLast => none
  uint8_t passiveLast;   // last passive sensor index (inclusive)
  int8_t cdev;           // 0=kCpu0 (Perf), 1=kCpu1 (Prime), 2=kGpu, -1=hot/critical monitor only
  const char *name;
};
constexpr unsigned kTsensCount = 7;
constexpr unsigned kTsensMaxSensors = 12;
constexpr unsigned kTsensTotalSensors = 55;
constexpr TsensCtrl tsens[kTsensCount] = {
  // tsens0@c229000 (5): [0..1] cpullc-0-0..1 -> Perf cluster 0, [2..4] qmx-0-0..2
  {0x0c229000u,  5, 0,  1,  0, "tsens0"},
  // tsens1@c22a000 (12): [0..11] cpu-0-0-0..cpu-0-5-1 -> Perf cluster 0 (6 Oryon cores)
  {0x0c22a000u, 12, 0, 11,  0, "tsens1"},
  // tsens2@c22b000 (7): [0..1] cpullc-1-0..1 -> Prime cluster 1, [2..6] qmx-1-0..4
  {0x0c22b000u,  7, 0,  1,  1, "tsens2"},
  // tsens3@c22c000 (4): [0..3] cpu-1-0-0..cpu-1-1-1 -> Prime cluster 1 (2 Oryon cores)
  {0x0c22c000u,  4, 0,  3,  1, "tsens3"},
  // tsens4@c22d000 (8): [0..3] nsphvx-0..3, [4..7] nsphmx-0..3
  {0x0c22d000u,  8, 1,  0, -1, "tsens4"},
  // tsens5@c22e000 (12): [0..10] gpuss-0..10 -> GPU, [11] ddr
  {0x0c22e000u, 12, 0, 10,  2, "tsens5"},
  // tsens6@c22f000 (7): [0..3] mdmss-0..3, [4..5] camera-0..1, [6] video
  {0x0c22f000u,  7, 1,  0, -1, "tsens6"},
};
constexpr unsigned kDdrCtrl = 5;
constexpr unsigned kDdrSensor = 11;

// Thermal safety envelope for 8.8" baldur chassis (in deci-C = 0.1 C). The junction ceiling is a proportional ramp with four
// knees; every profile falls to OPP 0 at 105 C. The silicon's own passive trip is 95 C in tb323fu-linux and 118 C in the live DT.
//   - Balanced (0, default, baldur-cpufreq=1): full speed below 90 C, then 90 -> 95 -> 100 -> 103 -> 105 C.
//   - Performance (1, baldur-cpufreq=2): full speed below 95 C, then 95 -> 98 -> 101 -> 103 -> 105 C.
//   - Quiet (2, kern.baldur_cpu.thermal_profile=2): 80 -> 85 -> 92 -> 98 -> 105 C and Android's own skin table (v0.2.5's default).
//   - Critical halt: >= 118.0 C for 3 consecutive 100 ms polls (300 ms) OR >= 122.0 C immediately
//     (stock live-fdt.dtb reset-mon-cfg is 125.0 C).
constexpr unsigned kProfileCount = 3;
constexpr int32_t kJunctionKnees[kProfileCount][4] = {
  {900, 950, 1000, 1030},
  {950, 980, 1010, 1030},
  {800, 850, 920, 980},
};
constexpr int32_t kHotDeciC = 1150;            // 115.0 C non-CPU/SoC hot trip -> Serious
constexpr int32_t kFloorDeciC = 1050;          // 105.0 C stock thermal-hal-config -> drop to OPP 0
constexpr int32_t kCriticalDebounceDeciC = 1180; // 118.0 C x 3 polls (300 ms) -> emergency halt
constexpr unsigned kCriticalDebounceTicks = 3;
constexpr int32_t kCriticalImmediateDeciC = 1220; // 122.0 C -> immediate emergency halt
constexpr uint64_t kTsensStaleMs = 1000;       // require fresh valid CPU TSENS within 1 s to unlock boost
constexpr unsigned kRecoveryStepMs = 200;      // ceiling recovery: +1 OPP, +2 from 10 C and +4 from 20 C below the first knee
constexpr unsigned kDropSteps = 2;             // OPPs one 100 ms sample takes away below the third knee
constexpr int32_t kRecoveryHystDeciC = 20;     // 2.0 C hysteresis before raising junction ceiling

// Smooth thermal sawtooth recovery dampening (opt-out: baldur-thermal-smooth=0).
// Strictly preserves kHotDeciC (115 C), kFloorDeciC (105 C -> OPP 0), kCriticalDebounceDeciC (118 C x 3),
// and kCriticalImmediateDeciC (122 C) without weakening any downward safety trip.
constexpr uint64_t kSawtoothWindowMs = 6000u;           // window to detect repeated drop->rise sawtooth cycles
constexpr unsigned kSawtoothTripCount = 2u;             // >= 2 drop episodes in window engages smooth settling
constexpr unsigned kSmoothRecoveryStepMs = 400u;        // 2x recovery step interval while settling near knee
constexpr int32_t kSmoothHystExtraDeciC = 20;           // +2.0 C extra hysteresis (4.0 C total) during oscillation
constexpr int32_t kSmoothCoolClearDeciC = 150;          // 15.0 C below knee[0] clears oscillation latch
constexpr int32_t kSmoothSlopeWarnDeciC = 35;           // +3.5 C / poll rapid heating holds recovery
constexpr int32_t kSmoothNearKneeBandDeciC = 60;        // 6.0 C below knee[0] band where rising temp holds recovery
constexpr int32_t kSmoothEquilibriumBandDeciC = 50;     // 5.0 C below knee[0] band capped near settled equilibrium
constexpr unsigned kSmoothEquilibriumHeadroomOpps = 2u; // max climb above settled floor while near knee[0]

// Board temperature ("quiet_therm", PMH0101 AMUX3_GPIO 0x14c) throttle gears, each cleared 2 C lower. Quiet is Android's default
// user case 0 (/vendor/etc/thermal-engine_cpu_0.conf, from tb323fu-linux baldur-skin-thermal.dtsi): it holds the CPU at
// 2.0 / 2.9 GHz from 43 C and at 1.0 / 1.75 GHz from 45 C, which a sustained desktop load reaches within minutes. tb323fu-linux's
// performance profile runs the same table 8 C higher on this tablet, below a fixed 58 C ceiling; the other two profiles stay inside
// that range, with a milder first gear before Android's caps.
struct SkinGear {
  int32_t enterMilliC;
  int32_t leaveMilliC;
  uint32_t cpu0CapKhz;
  uint32_t cpu1CapKhz;
  uint32_t gpuCapKhz;
};
constexpr unsigned kSkinGearCount = 4;
constexpr SkinGear kSkinGears[kProfileCount][kSkinGearCount] = {
  {{48000, 46000, 2899200u, 3763200u, 1200000u},
   {51000, 49000, 1996800u, 2880000u,  902000u},
   {54000, 52000,  998400u, 1747200u,  646000u},
   {57000, 55000,  384000u,  883200u,  222000u}},
  {{52000, 50000, 2899200u, 3763200u, 1200000u},
   {55000, 53000, 1996800u, 2880000u,  902000u},
   {57000, 55000,  998400u, 1747200u,  646000u},
   {58000, 56000,  384000u,  883200u,  222000u}},
  {{43000, 41000, 1996800u, 2880000u,  902000u},
   {45000, 43000,  998400u, 1747200u,  646000u},
   {47000, 45000,  384000u, 1017600u,  500000u},
   {49000, 47000,  384000u,  883200u,  222000u}},
};
}  // namespace sm8850
}
namespace sm8750thermal::scmi {
// Legacy SM8750 SCMI mailbox/shmem defaults (kept for existing host tests).
constexpr uint64_t kShmemTx=0x17b4e000, kMboxTx=0x17830000;
constexpr uint32_t kDoorbell=0x104, kShmemBytes=0x200;

// Verified SM8850 (baldur live-fdt.dtb) PDP SCMI 0x13 transport:
//   /soc/pdp-sram@81f08000/scmi-shmem@100 -> TX shmem at 0x81f08100 (size 0x80 B)
//   /soc/qcom,pdp0@0x19980000 -> TX mailbox doorbell at +0x104 (FastChannel dom0: 0x19980118/0x1998011c)
//   /soc/qcom,pdp1@0x1a980000 -> TX FastChannel dom1: 0x1a980118/0x1a98011c
//   RX block [0x17610000, 0x17630000) MUST NEVER be written!
namespace sm8850 {
constexpr uint64_t kShmemPage = 0x81f08000ULL;
constexpr uint32_t kShmemTxOff = 0x100u;
constexpr uint64_t kShmemTx = kShmemPage + kShmemTxOff;
constexpr uint32_t kShmemBytes = 0x80u;
constexpr uint64_t kMboxTx = 0x19980000ULL;
constexpr uint64_t kPdp1Tx = 0x1a980000ULL;
constexpr uint32_t kDoorbell = 0x104u;
constexpr uint64_t kRxForbiddenBase = 0x17610000ULL;
constexpr uint64_t kRxForbiddenEnd = 0x17630000ULL;

// Verified SM8850 (kaanapali.dtsi) CPUCP SCMI QCOM Generic Extension (0x80 / MEMLAT) transport:
//   /soc/sram@1d838000/scp-sram-section@0   -> TX shmem 0x1d838000 (0x200 B)
//   /soc/sram@1d838000/scp-sram-section@200 -> RX shmem 0x1d838200 (0x200 B)
//   /soc/mailbox@17620000 reg[1]            -> TX mailbox base 0x18830000 (reg[0]=0x17620000 is RX-only!)
constexpr uint64_t kCpucpShmemTx = 0x1d838000ULL;
constexpr uint64_t kCpucpShmemRx = 0x1d838200ULL;
constexpr uint32_t kCpucpShmemBytes = 0x200u;
constexpr uint64_t kCpucpMboxTx = 0x18830000ULL;
}  // namespace sm8850
}
namespace sm8750thermal::adc {
// Legacy SM8750 SPMI v7 arbiter windows.
constexpr uint64_t kSpmiCore=0xc400000, kSpmiCnfg=0xc42d000, kSpmiObsv=0xc440000, kSpmiChnls=0xc500000;
constexpr uint32_t kCoreBytes=0x3000, kCnfgBytes=0x1000, kObsvBytes=0x8000, kChnlBytes=0x1000;
enum class Gen : uint8_t { gen3, gen4 };
// What a channel is for. The first four are the charging-safety ones (package/include/Sm8750BoardTemps.h).
enum class Role : uint8_t { battery, charger, connector, connector2, board };

constexpr uint32_t kPullUpOhms = 100000;
constexpr uint32_t kFullScaleGen3 = 1u << 14, kFullScaleGen4 = 0xffff;
constexpr uint16_t kInvalidCodeGen3 = 0x8000;   // Gen3's "no data" marker (a valid mid-scale ratio on Gen4)

struct ChannelDesc {
  const char *name;        // short name: the console and the IORegistry
  const char *label;       // DT label
  const char *zone;        // DT thermal zone (minus "-thermal")
  uint16_t reg;            // DT reg: bus << 13 | SID << 8 | ADC channel
  Gen gen;
  uint16_t decimation;     // DT qcom,decimation
  uint16_t settleUs;       // DT qcom,hw-settle-time
  Role role;
  constexpr uint8_t bus() const { return uint8_t((reg >> 13) & 3); }
  constexpr uint8_t sid() const { return uint8_t((reg >> 8) & 0x1f); }
  constexpr uint8_t channel() const { return uint8_t(reg & 0xff); }
  constexpr uint32_t fullScale() const { return gen == Gen::gen4 ? kFullScaleGen4 : kFullScaleGen3; }
};

constexpr ChannelDesc xo={"xo","xo-therm","xo",0x44,Gen::gen3,1360,200,Role::board};
constexpr ChannelDesc skin={"skin","skin-therm","skin",0x144,Gen::gen3,1360,200,Role::board};
constexpr uint16_t kDecimations[3] = {85, 340, 1360};
constexpr uint32_t kSettleUs[16] = {15, 100, 200, 300, 400, 500, 600, 700, 1000, 2000, 4000, 8000, 16000, 32000, 64000, 128000};

// Verified SM8850 (baldur live-fdt.dtb) SPMI v8 arbiter & PMK8850 ADC5-Gen4 channels:
//   /soc/arbiter@c400000 (qcom,canoe-spmi-pmic-arb v8) + /soc/arbiter@c400000/spmi@c426000 (Bus 0)
//   /soc/arbiter@c400000/spmi@c426000/pmk8850@0/vadc@9000 (qcom,spmi-adc5-gen4, PPID 0x090)
namespace sm8850 {
constexpr uint64_t kSpmiCore = 0x0c400000ULL;
constexpr uint32_t kSpmiCoreBytes = 0x3000u;
constexpr uint64_t kSpmiChnlMap = 0x0c403000ULL;
constexpr uint32_t kSpmiChnlMapBytes = 0x8000u;
constexpr uint64_t kSpmiBus0Owner = 0x0c42a000ULL;
constexpr uint32_t kSpmiBus0OwnerBytes = 0x8000u;
constexpr uint64_t kSpmiObsv = 0x0c4c0000ULL;
constexpr uint32_t kSpmiObsvStride = 0x20u;
constexpr uint64_t kSpmiChnls = 0x0c900000ULL;
constexpr uint32_t kSpmiChnlStride = 0x200u;
constexpr uint32_t kMaxApids = 8192u;

constexpr ChannelDesc kXo = {"xo", "pmk8850_xo_therm", "xo", 0x0044, Gen::gen4, 340, 200, Role::board};
constexpr ChannelDesc kSkin = {"skin", "pmh0101_skin_therm", "skin", 0x0144, Gen::gen4, 340, 200, Role::board};
constexpr ChannelDesc kQuiet = {"quiet", "pmh0101_quiet_therm", "quiet", 0x014c, Gen::gen4, 340, 200, Role::board};
constexpr ChannelDesc kUsbConn = {"usb-connector", "pmih010x_usb_therm", "", 0x2747, Gen::gen4, 340, 200, Role::connector};
constexpr ChannelDesc kBattConn = {"battery-connector", "pmih010x_batt_therm_2", "", 0x274c, Gen::gen4, 340, 200, Role::connector2};
}  // namespace sm8850

constexpr int decimationIndex(uint16_t d)
{
  for (int i = 0; i < 3; ++i)
    if (kDecimations[i] == d) return i;
  return -1;
}
constexpr int settleIndex(uint32_t us)
{
  for (int i = 0; i < 16; ++i)
    if (kSettleUs[i] == us) return i;
  return -1;
}
}
