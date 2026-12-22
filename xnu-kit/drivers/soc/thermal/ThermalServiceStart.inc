// SPDX-License-Identifier: BSD-2-Clause-Patent
bool Sm8750Thermal::start(IOService *provider) {
    uint32_t baldurSkip = 0;
    if (PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip)) && baldurSkip) return false;
    if (!IOService::start(provider) || !prepareHardware()) return false;
    if (fastSwitchReady) {
        registerPerfcontrol();
        taskDemand = true;
    }
    startPolling();
    return true;
}
