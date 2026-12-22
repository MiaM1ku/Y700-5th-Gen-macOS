// SPDX-License-Identifier: BSD-2-Clause-Patent
bool Sm8750Thermal::start(IOService *provider) {
    uint32_t baldurSkip = 0, baldurThermal = 0, baldurCpufreq = 0;
    (void)PE_parse_boot_argn("baldur-skip-legacy", &baldurSkip, sizeof(baldurSkip));
    (void)PE_parse_boot_argn("baldur-thermal", &baldurThermal, sizeof(baldurThermal));
    (void)PE_parse_boot_argn("baldur-cpufreq", &baldurCpufreq, sizeof(baldurCpufreq));
    if (baldurSkip && !baldurThermal && !baldurCpufreq) return false;
    if (!IOService::start(provider) || !prepareHardware()) return false;
    if (fastSwitchReady || polledDemandReady) {
        registerPerfcontrol();
        taskDemand = true;
    }
    startPolling();
    return true;
}
