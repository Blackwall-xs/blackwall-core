# Audio and Video Sync Harness

Issue [#586](https://github.com/Blackwall-xs/blackwall-core/issues/586). The
harness measures audio-to-video alignment and audio queue health with both
clocks and the audio callback injected, so it runs deterministically without a
title, an audio device, a thread or a host clock.

- Header: [`../include/blackwall/audio/av_sync_harness.h`](../include/blackwall/audio/av_sync_harness.h)
- Source: [`../src/runtime/av_sync_harness.cpp`](../src/runtime/av_sync_harness.cpp)
- Live feed header: [`../include/blackwall/audio/av_sync_live.h`](../include/blackwall/audio/av_sync_live.h)
- Live feed source: [`../src/runtime/av_sync_live.cpp`](../src/runtime/av_sync_live.cpp)
- Tests: [`../tests/test_audio_video_sync.cpp`](../tests/test_audio_video_sync.cpp) (`test_audio_video_sync`, `cpu` label)

## Model

The frame clock is the reference timeline. A presented frame `k` is expected to
line up with audio sample `round(k * sample_rate / video_hz)`: at 60 Hz and
48 kHz that is 800 samples per frame.

- `SetFrameClock` injects the timestamp of frame `k` in microseconds on the
  shared timeline. The default is the nominal `video_hz` grid from zero.
- `SetAudioClock` injects the timestamp of audio callback `c` in microseconds on
  the same timeline. The default is the nominal sample-rate grid shifted by
  `audio_clock_skew_ppm`; a positive skew is a fast audio clock, so callbacks
  land sooner on the frame clock.
- `SetAudioCallback` injects how many samples the title produces at callback
  `c` when the device asks for `frames_per_audio_block`. The default fills the
  request; zero models a stalled audio thread and a large value models a burst
  that can overrun the queue.

The device consumes samples continuously at `sample_rate` shifted by
`audio_clock_skew_ppm` against the frame clock. Produced samples enter a bounded
queue of `budgets.max_queue_samples` samples. Consumption progress and the
queue are exact integer arithmetic over the injected timestamps.

## Budgets and failures

`SyncBudgets` carries explicit limits:

| Field | Meaning | Default |
| :--- | :--- | :---: |
| `max_drift_samples` | Largest absolute `played - expected` sample offset allowed at a presented frame | 48 (1 ms at 48 kHz) |
| `max_underruns` | Largest number of contiguous starvation stretches allowed | 0 |
| `max_overruns` | Largest number of production overruns allowed | 0 |
| `max_queue_samples` | Queue ceiling before the excess is dropped as an overrun | 48000 |

A failure is recorded when a limit is exceeded. It carries the offending clock
(`frame` or `audio`), the frame index, the offending sample index, the measured
value, the budget and one sentence detailing both the clock name and the sample
number:

- Drift: measured at each presented frame as `played_samples - expected_samples`.
  The clock named is the one whose timestamp is furthest from its own nominal
  grid at that point, so a skewed audio clock names `audio` and a burst of video
  frames names `frame`.
- Underrun: a contiguous stretch where the device wanted samples and the queue
  was empty. The sample is the first missing sample and the count is the number
  of starvation stretches.
- Overrun: a callback offered more samples than the queue ceiling could take.
  The sample is the first dropped sample and the count is the number of overrun
  events.

A run is `within_budget` when no limit is exceeded. Up to 64 failures are kept
in order; the counters and the verdict still reflect every violation past that.

## Evidence

`AvSyncEvidenceJson(result)` emits one `blackwall.av-sync.evidence/1` document:
rates, skew, budgets, frames presented, callbacks, samples produced, played,
dropped and missing, underrun and overrun counts, queue high-water mark, worst
drift and frame, failure count and the failure objects (each with `kind`,
`clock`, `frame`, `sample`, `measured`, `budget` and `detail`).

`present` is always `true` for a run that executed (audio evidence was
recorded); `within_budget` is the verdict. The document is valid JSON and its
`present` member is the boolean the Stage 4 playability record's `audio.present`
field reads, so the whole document can be used as the `audio` member of a
`blackwall.playability.evidence/1` record
([TITLE_BRINGUP.md](TITLE_BRINGUP.md) section 10.1). The verifier ignores
unknown members, so the extra measurements travel with the evidence, and it
judges the quality members of issue
[#948](https://github.com/Blackwall-xs/blackwall-core/issues/948): when the
`audio` object carries `within_budget`, `failure_count`, `underrun_events` and
`overrun_events`, `audio_present` requires `within_budget` true and
`failure_count` zero and names the worst drift and the starvation counts in its
detail. A legacy record with only `present` keeps the presence-only pass.

## Live feed

Issue [#619](https://github.com/Blackwall-xs/blackwall-core/issues/619). The
harness is deterministic and synthetic; the live feed drives the same counters
and failure shapes from the running pacer and the null XAudio2 output. It is
behind one class B switch, off by default:

| Switch | Value | Effect |
| :--- | :--- | :--- |
| `BLACKWALL_AV_SYNC_EVIDENCE` | a non-empty path | Arms the shared live accumulator; periodic checkpoints and the run-end write put one `blackwall.av-sync.evidence/1` document at that path. Unset or empty opens no file and changes nothing. A boot armed with `--run-dir DIR` publishes this switch to `DIR/av-sync.json` for that boot when it is unset or empty; an explicit caller value wins. |

`LiveAvSyncFeed` accumulates the harness fields (frames presented, audio
callbacks, samples produced, played, dropped and missing, underrun and overrun
events, queue high water mark, worst drift and the fixed 64-entry failure cap)
from events instead of a synthetic schedule:

- `PresentPacer::EndFrame` reports each closed frame index and timestamp;
  `SetLiveAvSyncRecorder` installs a direct recorder for tests and a pacer with
  none follows the process-wide recorder.
- The null XAudio2 output reports one typed `NullOutputStep` per 10 ms pass on
  the same steady clock: the requested samples from the voice format and the
  produced samples the title queued since the previous pass.
- The guest XAudio2 output path (`src/shims/xaudio2_guest.cpp`) reports into the
  same accumulator through one `GuestAvSyncFeed` per engine, armed when
  `BLACKWALL_AV_SYNC_EVIDENCE` names a path and the engine's host is the real
  output engine. The first started source voice reports its format once (the
  feed keeps the first rate pair and the pass block is that rate's 10 ms
  quantum, 480 samples at 48 kHz); every source buffer the host voice accepts
  adds its frames at the guest submission boundary, counted by the guest frame
  stride for a PCM voice and from the decoder for an XMA2 voice; and each host
  processing pass reports the frames queued since the previous pass at one
  steady clock read (`AvSyncSteadyNowUs`, never per sample). A guest engine that
  fell back to the silent output engine registers no feed and no pass bridge,
  because that engine feeds the accumulator itself, and whichever output path
  reports a pass first owns the feed for the rest of the run, so the null output
  engine and the guest output path never record the same pass twice. A
  submission burst past the live queue ceiling is dropped and counted as an
  overrun on the pass that reports it, the same accounting the null output
  engine's queue has, and a guest evidence document is byte-identical to the
  null output document for the same script. With the switch off the engine
  allocates no feed, registers no bridge and reads no clock.
- `NoteAudioFormat` takes the nominal rate pair from the active audio device
  format before the first event; a later change is ignored so the timeline
  keeps one rate pair.

The live state lives in one page every module of the process maps, keyed by
the process id, so the runner, the present pacer and the XAudio2 shim feed the
same accumulator. `AvSyncLiveRecorder::FromEnvironment` answers the process-wide
recorder or `nullptr`, read once per process; with the switch off the pacer and
the output engines do one cached pointer check per frame or pass and read no
extra clock. `AvSyncLiveRecorder::Finish` and
`FinishAvSyncEvidenceFromEnvironment` write the final document at run end, and
the pacer writes a periodic checkpoint every second of frame timestamps. The
emitted document is the same `AvSyncEvidenceJson` shape, with `present: true`,
so it drops into a playability record's `audio` member unchanged and passes
`VerifyPlayabilityEvidence`'s `audio_present` criterion.

**Run evidence directory (`--run-dir`, issue #923).** When a boot is armed with
`--run-dir DIR` and `BLACKWALL_AV_SYNC_EVIDENCE` is unset or empty, the runner
publishes the switch to `DIR/av-sync.json` before the guest and the shim
modules start. The boot-mode environment guard snapshots the switch first and
restores the caller's value when the boot returns, so a second boot in the same
process never inherits the first boot's path. An explicit caller value is left
untouched and wins: that path receives the document and the run directory logs
the named skip line for `av-sync.json`. At run end the audio document is
finished before the run-directory guard counts artifacts, so an in-process boot
that presented at least one frame or fed at least one audio pass writes
`av-sync.json` with schema `blackwall.av-sync.evidence/1` and `present: true`,
the emitter logs `artifacts=7/7`, and `blackwall run-evidence DIR` passes
`audio_present` from that document. A boot with neither a frame nor an audio
pass leaves the file absent and keeps the skip line
`skipped av-sync.json reason=no-audio-evidence-document (criterion:
audio_present)`. In child-process mode the child shim inherits the path and its
periodic checkpoints to `DIR/av-sync.json` are the evidence, because the parent
process observed no events of its own.

## What the tests cover

`test_audio_video_sync` runs the harness with no device and no host time:

- **Nominal playback**: 60 Hz video, 48 kHz audio, 480-sample blocks, 300
  frames. No failures, no underruns or overruns, drift within one sample, and
  two runs produce byte-identical evidence.
- **Presented frame alignment**: the frame timestamps come from the real
  `PresentPacer` schedule driven through its injected clock, timer wait and spin
  wait; the audio sample stays within the drift budget of the frame index.
- **Clock skew**: `+2000` and `-2000` ppm audio clocks drift past the 48-sample
  budget and every drift failure names the `audio` clock and its sample.
- **Stalled audio thread**: five callbacks that produce nothing empty the queue
  into one 2400-sample underrun beginning at sample 4800, named on the `audio`
  clock at sample 4800; the same stall passes with an underrun budget of one and
  a drift budget of 3000, and fails one event past the allowed count.
- **Burst of video frames**: frames 60 to 89 delivered at 2000 fps drift by -776
  samples at frame 61, sample 48024, named on the `frame` clock.
- **Overrun**: a 1441-sample production against a 960-sample queue drops 481
  samples at sample 3360, named on the `audio` clock.
- **Evidence**: the emitted document parses as JSON, and a nominal run's
  document works as the `audio` member of a playability evidence record that
  `VerifyPlayabilityEvidence` accepts, with the `audio_present` criterion
  passing.
- **Live feed nominal and determinism**: the real `PresentPacer` schedule on an
  injected clock and the null-output step function drive one `AvSyncLiveRecorder`
  for 300 frames at 60 Hz and 48 kHz with 480-sample blocks; the run stays in
  budget with no failures, a bounded drift, quiet underruns and overruns, and
  two runs emit byte-identical evidence. `NoteAudioFormat` updates the nominal
  rate pair before the first event and ignores a later change.
- **Live feed skew**: `+2000` and `-2000` ppm audio clocks trip the 48-sample
  drift budget through the live feed with the same failure shape the harness
  asserts: every failure names the `audio` clock and its sample, with no
  underruns or overruns.
- **Live feed stall and overrun**: five zero-production null-output passes empty
  the queue into one contiguous 2400-sample underrun at sample 4800 on the
  `audio` clock (passing with an underrun budget of 1 and drift budget 3000); a
  1441-sample pass against a 960-sample queue drops 481 samples at sample 3360
  on the `audio` clock.
- **Live feed evidence and checkpoints**: a run with an output path writes a
  parseable `blackwall.av-sync.evidence/1` periodic checkpoint before the final
  document, `Finish` is idempotent, the final text matches `EvidenceJson`, and
  the document passes `VerifyPlayabilityEvidence`'s `audio_present` criterion
  as the record's `audio` member.
- **Live feed switch**: in an unarmed child process the recorder is null, the
  switch off opens no file, `Finish` answers false and the pacer takes the same
  number of injected clock calls as a run with no recorder. In an armed child
  process (90 frames through the process-wide recorder and the runner finish
  hook) the switch writes a valid document whose `audio` member passes the
  playability verifier.
- **Guest output path**: a scripted guest voice submission sequence on the real
  `PresentPacer` timeline (no audio device) produces the same evidence document
  as the null output path for the same script: 300 frames, at least 490 audio
  callbacks, a within-budget run with bounded drift, and byte-identical
  evidence; the voice format is noted once and a later voice format does not
  move the timeline's rate pair; five guest passes that queue nothing record
  one 2400-sample underrun at sample 4800 on the `audio` clock; a 1441-frame
  guest burst against a 960-frame queue ceiling drops 481 samples at sample
  3360 on the `audio` clock; a feed with no recorder records nothing; and a
  recorder fed by `NullOutputStep` and then by a guest pass (and the reverse
  order) counts one pass, refusing the other path.
- **Run-directory arming and skip**: `PublishRunEvidenceAvSyncPath` publishes
  `DIR/av-sync.json` when the switch is unset or empty, leaves an explicit
  caller path untouched, leaves the switch alone for an empty directory, and an
  armed child process with neither a frame nor an audio pass answers false from
  the finish and leaves no document.

## Honest gaps

- The harness and the live feed are models, not captures: no retail title, no
  guest XAudio2 output (`xaudio2_guest.cpp`, `xma2_decoder.cpp`) and no host
  WASAPI device has been measured through them yet. Only the null XAudio2 output
  engine feeds the live recorder; the guest path is out of scope for this
  slice.
- A live run on a host audio device is hardware gated. The live feed is proven
  with injected clocks, the real `PresentPacer` and the null-output step
  function, and a synthetic armed process, not with two real drifting clocks.
- In a child-process boot the shim modules share their own process page, so a
  periodic checkpoint is written from that process while the runner's own run
  end document reports only the events its process observed.
- The queue model consumes continuously at the skewed clock rate rather than
  modelling a host audio callback's own jitter; an underrun is one contiguous
  starvation stretch, not one per sampled event.
- Audio clock skew is clamped to +/-500000 ppm and a run stops audio callbacks
  at four times the nominal count plus 256, so an injected clock that repeats a
  timestamp forever cannot spin the harness.
