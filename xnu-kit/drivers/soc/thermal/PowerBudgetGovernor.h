// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable closed-loop power-budget governor for SM8850 (baldur).
// Combines static per-mode CPU/GPU OPP caps with real-time SystemLoad (mW) feedback:
//   - Mode 0 (AC_UNLIMITED_20W): uncapped CPU/GPU, 20 W budget, thermal envelope only.
//   - Mode 1 (BAT_NORMAL_7W):    <= 7 W target, base caps 2.44/2.65 GHz + 646 MHz GPU, step-down on overrun.
//   - Mode 2 (BAT_LPM_5W):       <= 5 W target, base caps 1.44/1.75 GHz + 305 MHz GPU, step-down to floor.
#pragma once
#include <stdint.h>

namespace sm8750thermal::powerbudget {

enum class Mode : uint8_t {
    AcUnlimited20W = 0,
    BatNormal7W = 1,
    BatLpm5W = 2,
};

struct StepCaps {
    uint32_t cpu0Khz;
    uint32_t cpu1Khz;
    uint32_t gpuKhz;
};

constexpr unsigned kBatNormalSteps = 4;
constexpr StepCaps kBatNormalLadder[kBatNormalSteps] = {
    {2438400u, 2649600u, 646000u}, // step 0: base <= 7 W cap
    {1996800u, 2246400u, 500000u}, // step 1: mild overrun
    {1440000u, 1747200u, 366000u}, // step 2: sustained overrun
    { 998400u, 1382400u, 222000u}, // step 3: hard <= 7 W clamp
};

constexpr unsigned kBatLpmSteps = 4;
constexpr StepCaps kBatLpmLadder[kBatLpmSteps] = {
    {1440000u, 1747200u, 305000u}, // step 0: base <= 5 W LPM cap
    {1113600u, 1382400u, 222000u}, // step 1: light overrun
    { 768000u, 1017600u, 160000u}, // step 2: sustained overrun
    { 384000u,  768000u, 160000u}, // step 3: absolute minimum OPP floor
};

constexpr uint32_t defaultBudgetMw(Mode m)
{
    switch (m) {
        case Mode::BatNormal7W: return 7000u;
        case Mode::BatLpm5W: return 5000u;
        case Mode::AcUnlimited20W:
        default: return 20000u;
    }
}

constexpr uint32_t minNonZero(uint32_t a, uint32_t b)
{
    if (!a) return b;
    if (!b) return a;
    return a < b ? a : b;
}

struct Input {
    Mode mode = Mode::AcUnlimited20W;
    uint32_t customBudgetMw = 0u; // 0 = use mode default
    uint32_t systemLoadMw = 0u;   // 0 = telemetry unavailable
    uint32_t userGpuCapKhz = 0u;  // explicit kern.baldur_cpu.gpu_cap_khz
};

struct Decision {
    uint32_t cpu0CapKhz = 0u;
    uint32_t cpu1CapKhz = 0u;
    uint32_t gpuCapKhz = 0u;
    uint32_t activeBudgetMw = 20000u;
    uint8_t step = 0u;
};

class Governor {
  public:
    void reset()
    {
        mode_ = Mode::AcUnlimited20W;
        step_ = 0u;
        overTicks_ = 0u;
        underTicks_ = 0u;
    }

    Decision update(const Input &in)
    {
        if (in.mode != mode_) {
            mode_ = in.mode;
            step_ = 0u;
            overTicks_ = 0u;
            underTicks_ = 0u;
        }
        const uint32_t budget = in.customBudgetMw ? in.customBudgetMw : defaultBudgetMw(mode_);
        if (mode_ == Mode::AcUnlimited20W) {
            return {0u, 0u, in.userGpuCapKhz, budget, 0u};
        }

        const unsigned maxStep = (mode_ == Mode::BatLpm5W ? kBatLpmSteps : kBatNormalSteps) - 1u;
        const uint32_t recoverThreshold = (budget * 88u) / 100u; // 12% hysteresis band

        if (in.systemLoadMw > 0u) {
            if (in.systemLoadMw > budget) {
                underTicks_ = 0u;
                if (++overTicks_ >= 2u) {
                    overTicks_ = 0u;
                    if (step_ < maxStep) ++step_;
                }
            } else if (in.systemLoadMw < recoverThreshold) {
                overTicks_ = 0u;
                if (++underTicks_ >= 3u) {
                    underTicks_ = 0u;
                    if (step_ > 0u) --step_;
                }
            } else {
                overTicks_ = 0u;
                underTicks_ = 0u;
            }
        }

        const StepCaps &caps = (mode_ == Mode::BatLpm5W) ? kBatLpmLadder[step_] : kBatNormalLadder[step_];
        return {
            caps.cpu0Khz,
            caps.cpu1Khz,
            minNonZero(caps.gpuKhz, in.userGpuCapKhz),
            budget,
            step_,
        };
    }

    uint8_t currentStep() const { return step_; }

  private:
    Mode mode_ = Mode::AcUnlimited20W;
    uint8_t step_ = 0u;
    uint8_t overTicks_ = 0u;
    uint8_t underTicks_ = 0u;
};

} // namespace sm8750thermal::powerbudget
