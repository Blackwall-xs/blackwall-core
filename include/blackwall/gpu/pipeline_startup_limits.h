// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #525 - the AMD startup stability thresholds in one place.
//
// Three limits keep an AMD host's driver compiler from ending the process or
// exhausting memory during startup:
//
//  - the pipeline-creation guard's policy: on for every adapter vendor by
//    default, with an override switch;
//  - the in-flight driver compile job cap: eight by default (a single digit),
//    with an override switch;
//  - the warm-start preload ceiling: six tenths of the card memory budget,
//    with RAM and commit headroom floors, with override switches. The offline
//    warm-up and the in-run preload of issue #576 share the same ceiling.
//
// Every default and every environment switch name lives here. The parsers and
// the components that apply them live beside the thresholds they read, so a
// threshold changes in one place only.

#include <cstdint>
#include <string_view>

namespace blackwall::gpu {

// The pipeline-creation guard switch. States: auto (the default when unset,
// empty or unparseable: on for every adapter vendor, AMD and non-AMD alike), on,
// off. The words 1/true/yes and 0/false/no are accepted beside on/off,
// case-insensitive.
inline constexpr std::string_view kPsoCompilerGuardEnvVar = "BLACKWALL_PSO_COMPILER_GUARD";

// The in-flight driver compile job cap, in jobs. Single digit by design: above
// eight concurrent driver compiles the AMD compiler is the hazard the cap
// exists to bound. A plain decimal between 1 and 8; anything else keeps 8.
inline constexpr std::string_view kCompileJobCapEnvVar = "BLACKWALL_PIPELINE_COMPILE_JOBS";
inline constexpr uint32_t kDefaultCompileJobCap = 8;
inline constexpr uint32_t kMinCompileJobCap = 1;
inline constexpr uint32_t kMaxCompileJobCap = 8;

// The warm-start preload card ceiling, in tenths of the card memory budget.
// Six tenths leaves the world's own copies room under their own cap; the rest
// of the preload list loads on demand. A plain decimal between 1 and 10; zero or
// an invalid value keeps 6, and a larger number is capped at 10. The card figure
// is the book's `shader_bytes` proxy (the console shader byte length), not a
// measured driver PSO footprint.
inline constexpr std::string_view kPreloadCardTenthsEnvVar = "BLACKWALL_PRELOAD_CARD_TENTHS";
inline constexpr uint32_t kDefaultPreloadCardTenths = 6;
inline constexpr uint32_t kMaxPreloadCardTenths = 10;

// The RAM headroom floor, in MiB, checked against both free physical memory
// and the process's commit headroom before another preload is admitted, with
// the bytes already admitted by this run charged against both. Two GiB by
// default. A plain decimal above zero, capped at 1 TiB; zero or anything else
// keeps 2048.
inline constexpr std::string_view kPreloadRamFloorEnvVar = "BLACKWALL_PRELOAD_RAM_FLOOR_MB";
inline constexpr uint64_t kDefaultPreloadRamFloorMb = 2048;
inline constexpr uint64_t kMaxPreloadRamFloorMb = 1048576;
inline constexpr uint64_t kPreloadBytesPerMiB = 1024ull * 1024ull;

}  // namespace blackwall::gpu
