// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>

// The periodic all-thread stack sampler for bring-up forensics.
//
// Where the bring-up watchdog answers "is something deadlocked", the sampler
// answers "what is every thread doing over time". It is the tool for a boot
// whose worker threads appear but never start their loops: sampled every few
// seconds, the stacks name the spawn sites that ran, the loop bodies that
// never ran, and the wait every idle worker parks in.
//
// Opt-in by environment (BLACKWALL_THREAD_SAMPLE_MS), passive otherwise, and
// read-only: the walk suspends each thread for one CONTEXT and resumes it, the
// same capture the watchdog and the crash report already do.

namespace blackwall::runtime {

/// The sample interval in milliseconds taken from BLACKWALL_THREAD_SAMPLE_MS
/// (0 when the variable is absent, empty, or not a positive number).
unsigned ThreadSampleIntervalMs();

/// Starts the sampler when the environment asks for it. Returns true when the
/// sampler thread is running afterwards. Calling it again while it runs
/// returns true without starting a second thread.
bool StartThreadSampler();

/// Stops the sampler and joins its thread. Safe to call when it never started.
void StopThreadSampler();

/// True between a successful StartThreadSampler and StopThreadSampler.
bool ThreadSamplerRunning();

/// Formats one sample (the header line plus one line per thread) into `out`.
/// Exposed for the test: the same text the background thread writes to stderr.
/// Returns the bytes written, and `thread_count` the threads walked.
size_t FormatThreadSample(char* out, size_t cap, unsigned* thread_count);

}  // namespace blackwall::runtime
