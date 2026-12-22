// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics reader for BaldurStatus: lightweight Mach CPU/VM counters,
// 64-bit NET_RT_IFLIST2 live network throughput + packet/IPv4 telemetry,
// sorted CPU cluster frequency domains, GPU/display/storage/uptime state,
// and AppleSmartBattery power telemetry.
#import <Foundation/Foundation.h>

typedef struct {
    BOOL valid;
    double totalPercent;
    double userPercent;
    double systemPercent;
} BaldurCpuSample;

typedef struct {
    BOOL valid;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t appBytes;
    uint64_t wiredBytes;
    uint64_t compressedBytes;
    uint64_t availableBytes;
    double usedPercent;
} BaldurMemSample;

typedef NS_ENUM(NSInteger, BaldurNetLinkKind) {
    BaldurNetLinkNone = 0,
    BaldurNetLinkWiFi,
    BaldurNetLinkEthernet,
    BaldurNetLinkCellular,
};

typedef struct {
    BOOL valid;
    BOOL activeLink;
    BaldurNetLinkKind primaryKind;
    char primaryInterface[16];
    uint64_t rxBytesPerSec;
    uint64_t txBytesPerSec;
    uint64_t sessionRxBytes;
    uint64_t sessionTxBytes;
    uint64_t totalRxPackets;
    uint64_t totalTxPackets;
    uint64_t totalErrors;
} BaldurNetSample;

typedef struct {
    unsigned cores;
    uint32_t currentKhz;
    uint32_t maxKhz;
    uint32_t ceilingKhz;
    double tempC;
    BOOL tempValid;
    BOOL valid;
} BaldurClusterInfo;

enum { kBaldurMaxClusters = 4 };

typedef struct {
    unsigned clusterCount;
    BaldurClusterInfo clusters[kBaldurMaxClusters];
    BOOL cpuModeValid;
    int cpuMode;          // kern.baldur_cpu.mode: 0 boot, 1 fixed, 2 load governor
    BOOL cpuTempValid;
    double cpuTempC;      // Sm8750Thermal hottest-cpu-deci-c / 10.0
    BOOL speedLimitValid;
    uint32_t cpuSpeedLimitPct;
    BOOL loadValid;
    double load1m;
    double load5m;
    double load15m;
    BOOL swapValid;
    uint64_t swapUsedBytes;
    uint64_t swapTotalBytes;
    BOOL pressureValid;
    int pressureLevel;    // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical

    char primaryIpv4[24];
    char activeIfList[64];

    BOOL gpuValid;
    uint32_t gpuMaxMhz;
    uint32_t gpuCeilingMhz;
    BOOL gpuIrqActive;

    BOOL displayValid;
    uint32_t displayWidthPx;
    uint32_t displayHeightPx;
    uint32_t displayRefreshHz;
    BOOL backlightValid;
    int backlightPct;

    BOOL storageValid;
    uint64_t storageTotalBytes;
    uint64_t storageUsedBytes;
    uint64_t storageAvailBytes;

    BOOL uptimeValid;
    uint64_t uptimeSeconds;
    uint32_t lastResetUsbStep;   // Sm8750UsbHost sm8750-usbhost-last-step: the previous boot reset during a USB host loan (0: none)
    char kernelRelease[32];
} BaldurMenuDetails;

typedef struct {
    BOOL valid;
    BOOL online;          // AppleRawExternalConnected (fallback: ExternalConnected)
    BOOL externalConnected;
    BOOL charging;
    BOOL fullyCharged;
    int percent;
    int voltageMv;
    int amperageMa;
    double temperatureC;
    BOOL temperatureValid;
    unsigned timeToFullMin;
    unsigned timeToEmptyMin;
    uint32_t adapterWatts;
    char adapterDescription[64];
    BOOL telemetryValid;
    uint32_t systemVoltageInMv;
    uint32_t systemCurrentInMa;
    uint64_t systemPowerInMw;
    int64_t batteryPowerMw;
    uint64_t systemLoadMw;
} BaldurPowerSample;

NS_ASSUME_NONNULL_BEGIN

@interface BaldurMetricsCollector : NSObject

- (instancetype)init;
- (BaldurCpuSample)sampleCpu;
- (BaldurMemSample)sampleMemory;
- (BaldurNetSample)sampleNetwork;
- (BaldurMenuDetails)sampleMenuDetailsForPrimaryInterface:(nullable const char *)primaryIf;
- (BaldurPowerSample)readPowerFull:(BOOL)full;

@end

NS_ASSUME_NONNULL_END
