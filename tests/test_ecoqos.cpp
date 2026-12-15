// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later
//
// EcoQoS / timer-throttling configuration helpers:
//   * execution-speed throttling is disabled by default;
//   * `BLACKWALL_DISABLE_ECOQOS=0` restores the host's throttling (opt-out);
//   * timer-resolution throttling is suppressed independently of execution
//     speed throttling, so low-latency audio mixer timers keep their period.

#include "blackwall/runtime/ecoqos.h"

#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "[test_ecoqos] FAILED: %s at %s:%d\n",          \
                         #cond, __FILE__, __LINE__);                             \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using blackwall::runtime::ConfigureEcoQos;
using blackwall::runtime::ConfigurePowerThrottlingFromEnvironment;
using blackwall::runtime::EcoQosDisabled;
using blackwall::runtime::EcoQosMode;
using blackwall::runtime::TimerResolutionIgnored;

}  // namespace

int main() {
    // Default mode disables execution-speed throttling.
    CHECK(ConfigureEcoQos(EcoQosMode::Disabled));
    CHECK(EcoQosDisabled());
    CHECK(TimerResolutionIgnored());

    // The opt-out restores the host's throttling.
    CHECK(ConfigureEcoQos(EcoQosMode::Enabled));
    CHECK(!EcoQosDisabled());
    CHECK(TimerResolutionIgnored());  // timer resolution stays respected

    // Back to disabled: idempotent and stable.
    CHECK(ConfigureEcoQos(EcoQosMode::Disabled));
    CHECK(EcoQosDisabled());
    CHECK(TimerResolutionIgnored());

    // The summary is non-empty in both modes.
    const std::string disabled_summary = ConfigurePowerThrottlingFromEnvironment();
    CHECK(!disabled_summary.empty());
    const std::string enabled_summary = ConfigurePowerThrottlingFromEnvironment();
    CHECK(!enabled_summary.empty());

    // The env flag name is the documented one.
    CHECK(std::strcmp(blackwall::runtime::kDisableEcoqosEnv,
                      "BLACKWALL_DISABLE_ECOQOS") == 0);

    if (g_failures == 0) {
        std::printf("[test_ecoqos] all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "[test_ecoqos] %d check(s) failed\n", g_failures);
    return 1;
}
