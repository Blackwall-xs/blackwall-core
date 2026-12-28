// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Issue #422 and #424: the bounded-child machinery both `blackwall diagnose`
// and `blackwall matrix` run a boot behind.
//
// One child process, its stdout and stderr captured to a log file, a wall
// clock, a hard timeout and an exit code. The boot is allowed to fault,
// fast-fail or hang, and none of that may take the caller down with it. The
// forensics switches live in the child's environment because the shims are
// separate DLLs with their own copy of the code, so the environment is armed
// here before the child starts.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace blackwall::runtime {

// The bounded boot's own outcome, as the runner observed it.
struct BoundedBootOutcome {
    bool ran = false;
    bool timed_out = false;
    int exit_code = 0;
    uint64_t wall_ms = 0;
    std::string log_path;
    // Issue #1228: whether the child ran inside a kill-on-close job object.
    // `job_containment_refusal` names the setup stage that failed and is empty
    // when the child was contained. The fields are additive and leave the
    // child exit code and evidence layout unchanged.
    bool job_contained = false;
    std::string job_containment_refusal;
};

// What one bounded child asks for. `args` are the arguments after the
// executable, in order. `env` pairs are set for the child alone and restored
// once it ends, so one configuration's toggle never leaks into the next.
struct BoundedBootRequest {
    std::string executable;
    std::vector<std::string> args;
    unsigned timeout_seconds = 120;
    std::string log_path;
    std::string label = "boot";  // prefix of the diagnostics printed here
    std::vector<std::pair<std::string, std::string>> env;
};

// The full path of the running executable, or `blackwall.exe` when it cannot
// be read.
std::string CurrentExecutablePath();

// Arms the bring-up forensics in this process (`BLACKWALL_AV_TRACE`,
// `BLACKWALL_SYNC_TRACE`, `BLACKWALL_DRED`, the thread sampler interval and
// the DXIL, PSO and minidump directories), so a child started after this call
// inherits them. A no-op off Windows.
void ArmForensicsEnvironment(const std::string& dxil_dir, const std::string& pso_dir,
                             const std::string& dump_dir, unsigned sample_interval_ms);

// One Windows command line: the executable quoted, then every argument quoted
// by the system's own rules. Exposed so a caller can also print the command it
// plans to run.
std::string BuildCommandLine(const std::string& executable,
                             const std::vector<std::string>& args);

// Runs the child until it exits or the timeout elapses. On Windows the child
// is created with no window and its stdin on NUL; off Windows nothing is
// started and the outcome reports `ran == false`.
BoundedBootOutcome RunBoundedBoot(const BoundedBootRequest& request);

// Shared file helpers for the commands that own an artifact directory.
bool EnsureDirectory(const std::string& path);
std::string ReadWholeFile(const std::string& path);
bool WriteWholeFile(const std::string& path, const std::string& text);

// A local timestamp `YYYYMMDD-HHMMSS` for a default artifact directory name.
std::string LocalTimestampName();

}  // namespace blackwall::runtime
