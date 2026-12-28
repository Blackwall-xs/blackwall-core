# Title Bring-Up — the first Stage 4 title run

Last Updated: 2026-12-17

> **Status note (2026-12-17): still open.** This page records the 2026-12-08 run and
> is kept as it was measured. Title bring-up (N11) is still open, tracked by
> [#274](https://github.com/Blackwall-xs/blackwall-core/issues/274) (reach a first
> frame), [#275](https://github.com/Blackwall-xs/blackwall-core/issues/275) (30 fps on
> a discrete AMD GPU) and
> [#421](https://github.com/Blackwall-xs/blackwall-core/issues/421) (guest-internal
> workstream on the first-frame path). No title boots to a frame today. The
> blocker recorded below ([#130](https://github.com/Blackwall-xs/blackwall-core/issues/130))
> is closed (COMPLETED, 2026-12-09). Bring-up attempt #2, with the boot trace on, is
> [#272](https://github.com/Blackwall-xs/blackwall-core/issues/272), diagnosed in
> [#273](https://github.com/Blackwall-xs/blackwall-core/issues/273) and handed off to
> PR [#280](https://github.com/Blackwall-xs/blackwall-core/pull/280) (merged), with follow-ups
> [#277](https://github.com/Blackwall-xs/blackwall-core/issues/277) and
> [#279](https://github.com/Blackwall-xs/blackwall-core/issues/279), both closed. A 2026-12-13
> hardware run recorded in [#274](https://github.com/Blackwall-xs/blackwall-core/issues/274)
> reaches device creation, the display-mode query, command allocators and command-list
> closes before faulting, Present not reached; live work stays under #274, #275
> and #421.

This is the record of the first run of a commercial title through the runner, the
Stage 4 gate's evidence file ("measured per title"). It states what the runner did,
what it measured, and what stopped it. **The title does not boot to a frame**: it
traps inside its own image before it makes its first graphics call, and the run is
documented here as a blocker rather than a result.

Two rules hold for every number below. No game data, asset, executable or capture
is in this repository; what is recorded is the runner's own output, the title's
package metadata (title id, version, import counts) and one address inside the
title's image. The run is local only — CI never touches a title.

## 1. What was run

| | |
| :--- | :--- |
| Runner | `blackwall` at this branch's head, MSVC 14.44 x64, Ninja, `Release`, `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` |
| Host | Windows 11 (build 26300), 16 logical CPUs, 32 GB RAM |
| Host adapter as the runner saw it | Microsoft Basic Render Driver (WARP), D3D12Core `6.2.26100.9818`, Shader Model 6.8, resource binding tier 3, DXR 1.1, **wave lanes 4..4** |
| Title | Grand Theft Auto VI, title id `7952987A`, `RockstarGamesInc.28872443D20A` v1.0.2.1, native XboxGen9 (Game Core) package |
| Commands | `blackwall inspect <package>`, `blackwall boot <package> --headless`, `blackwall boot <package> --headless --in-process` |

`--headless` names the mode the run used after this; `--in-process` maps the
title's own image into the runner's process instead of starting it as a child,
which is the path the crash report below comes from. Neither run is in CI: a
title is never part of a test target.

The wave-lane note matters for something this run never reached: the WARP adapter
of this session reports a 4-lane wave, and the lifter declares the console's 32- or
64-lane wave, so a lifted RDNA2 stage would be validated and passed through but not
compiled on this adapter (the `[CORE-E3]` and `F21` behaviour). It is recorded
because it is the ceiling a later graphics run on this host would hit, not because
this one hit it.

## 2. What the package inspection reported

`blackwall inspect` reads the package's `MicrosoftGame.Config`, checks the primary
executable is a PE64 and walks its import table. For this title:

| Quantity | Value |
| :--- | :---: |
| Import modules | 68 |
| Imported functions | 587 |
| Routed to a replacement (HLE) module | 109 |
| Routed to a title DLL in the package | 135 |
| Routed to a Windows DLL | 305 |
| Left as a logged stub | 38 |

The 38 stubs are the imports this tree does not implement: 22 `libHttpClient.GDK`
(`HCHttpCall*`, `HCSettings*`, `HCTrace*`, `HCCleanupAsync`) and 16
`Bink2Scarlett` (`BinkOpenWithOptions`, `BinkDoFrameAsync*`, `BinkSetMemory`,
`BinkGetKeyFrame`, `BinkSetSoundSystem`, …). Both shims exist and both exports
lists stop short of what the title imports, so the loader falls back to the stub
thunk and the call returns a zero answer to the title. Both gaps are filed:
[#131](https://github.com/Blackwall-xs/blackwall-core/issues/131) for the HTTP
group and [#132](https://github.com/Blackwall-xs/blackwall-core/issues/132) for
the movie group.

## 3. What the run measured

Three runs of each path, on the same host, back to back. "Wall" is the runner
process's own wall clock, measured from the shell.

| Path | Guest result | Runner output | Wall (3 runs) |
| :--- | :--- | :--- | :---: |
| Child process (the title started by Windows, the shims on its search path) | `2147483651` (`0x80000003`, `STATUS_BREAKPOINT`) | `[boot] Error: Guest process exited with non-zero code: 2147483651 (0x80000003)`, exit `1` | 1094 / 1117 / 1152 ms |
| In-process (the title mapped by the loader, its entry point called) | `0x80000003` | the crash report below, exit `3` | 1930 / 2456 / 2554 ms |

| Stage 4 metric | This title, this run |
| :--- | :--- |
| Frames rendered | **0** |
| Frames presented | **0** |
| Rendered fps | not measurable (0 frames) |
| Presented fps | not measurable (0 frames) |
| Frame time (mean / p95 / p99) | not measurable (0 frames) |
| Boot to first frame | not reached |
| Fidelity | **no frame exists to compare** |
| Peak working set of the runner (in-process path, sampled every 20 ms) | 6.2 MB |

A zero is the honest reading and not a missing one: the runner counts a frame when
a present is paced through `PresentPacer`, and no present was ever submitted.

## 4. The blocker, symbolized

The in-process run installs the crash reporter (`include/blackwall/runtime/crash_report.h`)
around the call into the title's entry point. It printed, identically in all three
runs:

```
[Blackwall][crash] in-process native entry point of game_scarlett_master.exe
  BREAKPOINT (0x80000003) at <guest_entry>
  #0 <guest_entry> <title_module+<entry_rva>> (guest)
  ...
```

The image is mapped at its preferred base, so the frame reads directly as an
offset into the title's own `.text`, which is 96 MB of the image's 185 MB. The
title exports no `ScarlettGuestMain`, so the run enters at the image's own PE
entry point (`<image_entry_point>`) rather than at a console guest entry. What
the run has established, and what it has not:

- **Established.** The loader maps the image, resolves 587 imports, relocates
  nothing (preferred base), and reaches the entry point. The fault is inside the
  title's own code, at the same byte every run, within about two seconds of the
  call, and it is a deliberate `int3` — not an access violation, not a bad
  instruction, not a host bug showing through.
- **Established.** With the shims' own call logging on (`--trace`, which sets
  `BLACKWALL_TRACE=1`) no shim logged a call before the trap, and no D3D12.X
  entry point was reached: the runner printed no device, adapter or present
  line. The title's own start-up is what stops, before the graphics layer is
  asked for anything.
- **Not established.** *Why* it traps. The candidate classes are the ones this
  code path can produce: a console-only branch taken because an API answered
  something the title did not expect, a package-mount or archive-open failure, or
  a start-up state the title reads out of its own image. At the time of the run
  nothing in the runner observed the file and API calls that precede the trap, so
  naming one of those classes would have been a guess. The trace in §5 now
  observes them; until a run with the switch on is recorded here, it is still a
  guess.
- **Not established.** Anything about rendering. There is no frame, no
  translated pipeline, no D3D12.X call and therefore no fidelity comparison.

Dated note (2026-12-17, issue #621): the package-mount class also had a
runner-side collision path. The runner mapped the package folder to a fixed `G:`
and refused silently when the host already had a drive on that letter, so the run
set the working directory to the package folder instead and booted with no
mapping, and a title that opened its own package path through `G:` read the
unrelated host volume. The runner now prints one named `[Blackwall][vfs]` line
for the collision (`letter-busy-foreign-volume`, `letter-busy-own-mapping`,
`letter-busy-stale-mapping`), maps the first free letter above the preference, publishes that chosen letter in
`BLACKWALL_PACKAGE_DRIVE`, or refuses to boot with `--require-drive`. `G:` stays the
default preference and a host with `G:` free behaves as before. The drive letter
can be changed with `--package-drive <letter>`, `BLACKWALL_PACKAGE_DRIVE` or the
profile key `package_drive`. This change does not explain the trap recorded
above.

The child-process row is not a second opinion on the same failure. In that mode
Windows loads the title's imported DLLs from the package directory first, and the
package ships the console builds of `Bink2Scarlett.dll` and
`libHttpClient.GDK.dll`, which cannot run on a Windows host. The row is recorded
because it is what `blackwall boot` without `--in-process` did at the time of
this run, and its crash is not attributable to the loader. Dated note
(2026-12-17, issue #563): a no-flag `blackwall boot` now maps in-process, and
the child process is selected by `--mode child`, `--child-process` or
`--no-in-process`.

## 5. What was added to the runner for this

The first pass added the only code the run itself needed and did not have: a way
to see where a guest
faults: the symbolizer (`crash_symbolizer.h`, N09) could name an address but
nothing handed it an exception. `crash_report.h` / `crash_report.cpp` install a
last-chance filter around the in-process call into the guest, print one symbolized
block to stderr, and pass the exception on, so the process still dies of it and
anything already chained (the package drive's own cleanup) still runs. A run that
returns normally prints nothing. `test_crash_report` judges it against a real
unhandled access violation in a child process, not against a string the test
built. The in-process non-zero exit now also prints the host's hex code, as the
child path already did.

Cost on a normal run: one filter install and one removal per boot; no allocation
on the fault path beyond the report itself.

The second pass (N12) added the start-up trace §4 said was missing:
`boot_trace.h` / `boot_trace.cpp` record three observations and the crash report
prints them under the symbolized block.

| Observation | Where it is taken |
| :--- | :--- |
| Last file opened | The virtual-drive hooks the guest's `CreateFileW` / `CreateFileA` / `CreateFile2` imports resolve to, plus the loader's own map of the title's image. The path recorded is the one the guest asked for, and a failed open records the host's error code. |
| Last import resolved | Each IAT resolution the loader patches while it maps the image, with the route it took (`hle`, `host`, `title-dll`, `stub`). |
| Last call routed into a replacement | Every call through a patched IAT slot. |

The third one is not a logger added to 20 shims. While the trace is armed, each
IAT slot the loader patches is bound to a generated 32-byte tracing thunk that
stores the import's id, increments a counter and jumps to the real target. The
three instructions use rip-relative memory operands only: no register, no flag and
not the stack is touched, so a guest cannot tell the thunk from the function it
imported, and one memory write per call is the whole cost. That one mechanism
covers a shim DLL export, an HLE override and a logged stub thunk alike, which is
what makes "no shim was called" checkable instead of inferred from the shims' own
logging.

```
blackwall boot <package> --headless --in-process --boot-trace
...
[Blackwall][crash] in-process native entry point of game_scarlett_master.exe
  BREAKPOINT (0x80000003) at <guest_entry>
  ...
[Blackwall][boot-trace] in-process start-up, times are ms after the trace was armed
  files opened:         12  last +1831.4 ms  <path> [failed, host error 2]
  imports resolved:    587  last +88.1 ms  libHttpClient.GDK!HCHttpCallCreate [stub]
  routed calls:          3  last              xgameruntime.dll!XGameRuntimeInitialize
```

The shape of that block is the diagnosis. A failed open at the end of the run is
the package/archive class; a routed call into a stub is the console-only branch
taken because an API answered zero; neither, with the last event long before the
trap, is start-up state read out of the title's own image.

The trace is a switch and it is off by default: without `--boot-trace` (or
`BLACKWALL_BOOT_TRACE=1`) nothing is recorded, no slot is bound to a thunk, and the
run is byte-identical to one before this change. `test_boot_trace` holds both
halves - the off state changes nothing, the on state records the three
observations, a traced slot still reaches the import it was built for, and a real
child that faults prints the trace under its crash report.

What the trace does not see: an open a *shim* performs on the guest's behalf
(`DStorageOpenXvdFile` and the other dstorage entry points read the archive
themselves, in the shim's own module), and a delay-loaded import the Windows
delay-load helper resolves after the loader has patched the slot. Both are named
here rather than papered over, because they are the two ways a package open could
be missed.

### Excluded blocker classes

Issue [#137](https://github.com/Blackwall-xs/blackwall-core/issues/137) names the
two gaps above as candidate blocker classes for the `STATUS_BREAKPOINT` of §4.
Neither is the class. The reasoning for each is below, and it is evidence-based:
it uses what the run recorded, not what the code might do in a different run.
Neither gap is *confirmed* excluded by a run of its own, because the title
package cannot be read or booted here, so both remain named blind spots of the
boot trace. What the exclusion removes is each gap's ability to explain *this*
trap, not its ability to hide a future one.

**Gap 1: archive open performed by the shim itself, via `DStorageOpenXvdFile`
(`src/shims/dstorage_shim.cpp`).** The shim opens the XVD through its own
`std::ifstream` on a host path: `DStorageOpenXvdFile` calls
`XvdContainer::OpenFile` (`src/loader/xvd_container.cpp`), which does the
`std::ifstream` open and the header parse itself. That open is invisible to
import routing, and the shim logs nothing at that point, so the opened archive
path is never recorded by the runner.

Excluded as the `STATUS_BREAKPOINT` class: the trap is a deterministic `int3` in
the title's own `.text` at `<guest_entry>`, reached before any shim call was
logged and before any D3D12 call. No archive open was in flight when the trap
fired. An archive-open failure would surface as an `HRESULT` from
`DStorageOpenXvdFile`, not as an `int3`. Not confirmed as the class; it remains
a named blind spot of the boot trace.

**Gap 2: delay-loaded import resolved by the Windows delay-load helper
(`src/loader/pe_mapper.cpp` §4.4).** Delay imports are resolved eagerly through
the routing table only when `import_routing` is on.
`EmulatorConfig::import_routing` defaulted to `false`
(`include/blackwall/core/config.h`), so with the default config delay imports
were left to the Windows delay-load helper on first call. Dated note
(2026-12-17, issue #563): the field is now `std::optional<bool>` and resolves to
true in the interactive default boot mode, so a no-flag `blackwall boot`
resolves delay imports eagerly; the paragraph above describes the run this
section records, before that change.

Excluded as the `STATUS_BREAKPOINT` class: delay-load resolution happens on an
import *call*, and no import call was logged before the trap, so the delay-load
helper had no opportunity to run before the trap. Not confirmed as the class; it
remains a named blind spot.

The trace is not a re-run of the title: no title data was read to build it, and
§4's "not established" stands until a run with the switch on is recorded there.

## 6. Where the figure of record stands

- `ctest`: **89/89** on this tree (`Release`, MSVC 14.44 x64 + Ninja,
  `-DBLACKWALL_WARNINGS_AS_ERRORS=ON`, measured 2026-12-09), the `test_crash_report`
  of N11 and the `test_boot_trace` of N12 included.
- Gates `G1`–`G4`: `python tools/check_gates.py` passes.
- No title data, personal path, binary or capture is in this change.

## 7. Open issues from this run

| Issue | What it holds |
| :--- | :--- |
| [#130](https://github.com/Blackwall-xs/blackwall-core/issues/130) | The blocker in §4: the title's `STATUS_BREAKPOINT`, the evidence, why it is not yet diagnosed, and what would close it |
| [#131](https://github.com/Blackwall-xs/blackwall-core/issues/131) | The 22 `libHttpClient.GDK` imports that answer from the stub thunk |
| [#132](https://github.com/Blackwall-xs/blackwall-core/issues/132) | The 16 `Bink2Scarlett` imports that answer from the stub thunk |

The `libHttpClient.GDK` half of the table is implemented (issue #131). The shim
now exports all 22 names, each of them answers from the call object instead of
returning zero, and import routing on a synthetic guest that imports the same
group reports them as `replacement` with `logged_stub=0`. The figures in §1–§4
are left as the N11 run measured them: the title itself has not been re-run
against the new exports, so this document's `38` stubs and the §2 sentence about
the HTTP exports are the pre-fix state, and a re-run should find 16.

## 8. Next steps, in the order they unblock things

1. **Name the trap.** Instrument the in-process start-up so the last file opened,
   the last import resolved and the last shim call are printed beside the crash
   report. That is §5's N12 trace, and it is in the tree behind `--boot-trace`;
   what is still missing is the run with the switch on. One run then separates
   "the title could not open its package" from "an API answered wrong" instead of
   guessing between them.
2. **Close the stub gap.** Implement the 22 `libHttpClient.GDK` and 16
   `Bink2Scarlett` imports the title actually uses, so no call returns a zero
   answer to a title that expects the console's.
3. **Then measure.** With a frame reached, the Stage 4 profile
   (`blackwall.bench` targets) has a per-title row to fill: frame time,
   rendered vs presented fps, bytes copied per frame and the resolution ladder,
   against thresholds rather than against nothing.
4. **Then judge the run.** A Stage 4 run is playable only when its evidence
   record meets the acceptance criteria of section 9; the verifier of section
   10 checks a record against them and names every field that is missing.

## 9. Playability acceptance criteria (Stage 4 pass bar)

Added 2026-12-17 (issue [#562](https://github.com/Blackwall-xs/blackwall-core/issues/562)).
This is the shared pass bar for "a playable AAA title run". Booting to a frame
is one criterion, not the whole bar. A run is **playable** when its run evidence
record satisfies all ten criteria at one of the generic performance budget
tiers:

| Criterion | What must hold | Evidence fields |
| :--- | :--- | :--- |
| `boot` | The run wrote a boot report with an exit class. | `boot_report.schema`, `boot_report.exit_class` |
| `first_frame` | At least one frame was presented. | `boot_report.frames_presented` |
| `sustained_frame_rate` | The presented frame rate held the selected tier's floor over a window of at least 60 s. | `sustained.presented_fps`, `sustained.seconds`, `tier` |
| `frame_pacing` | The pacing sample's p95 and p99 frame periods stayed inside the selected tier's ceilings and its hitch count stayed inside the hitch budget (at most 1 percent of the sampled frames, rounded down). | `pacing.p95_us`, `pacing.p99_us`, `pacing.hitches`, `pacing.frames`, `pacing.seconds`, `tier` |
| `no_fatal_fault` | Clean exit class, no device loss, no fault recorded. | `boot_report.exit_class`, `boot_report.device_lost`, `boot_report.fault` |
| `input_present` | Input evidence is present. When the `input` object also carries `latency_sample_count` and `max_latency_frames` (top level or under `high_water`), `max_latency_frames` must not exceed the tier's input latency budget of 2 presented frames (`kMaxInputLatencyFrames`); a record with only `present` keeps the presence-only pass and names latency as not judged, and `latency_sample_count` equal to 0 passes as no latency samples. | `input.present`, and when carried `input.latency_sample_count`, `input.max_latency_frames` or `input.high_water.max_latency_frames` |
| `audio_present` | Audio evidence is present. When the `audio` object also carries the AV-sync quality members, `audio.within_budget` is true and `audio.failure_count` is zero; a legacy record with only `present` keeps the presence-only pass and names the absent quality fields in the detail. | `audio.present`, and when carried `audio.within_budget`, `audio.failure_count`, `audio.underrun_events`, `audio.overrun_events`, `audio.worst_drift_samples` |
| `save_present` | Save evidence is present and both the read-back and restart round-trip checks passed. | `save.present`, `save.readback_ok`, `save.restart_ok` |
| `memory_headroom` | Measured peak commit stayed inside the run's memory budget, the VRAM band `budget_status` is not `fail`, and a `memory.growth` report at or above 3 samples does not flag growth; a run longer than 300 s must carry `memory.growth` with `samples` and `growth_detected`. | `memory.measured`, `memory.peak_commit_bytes`, `memory.budget_bytes`, `memory.budget_status`, `sustained.seconds`, and on runs longer than 300 s `memory.growth.samples`, `memory.growth.growth_detected` |
| `evidence_completeness` | Every required field is present and has the right type. | the whole record |

The `audio` object may be the `blackwall.av-sync.evidence/1` document of
[AV_SYNC.md](AV_SYNC.md): it carries `present`, the measured drift, underrun
and overrun counters against their budgets, and the failures with the clock and
sample they name; the verifier ignores its extra members. The live session
reads one such document from the path `BLACKWALL_AUDIO_EVIDENCE` names at run
end and folds it into `audio` (issue
[#744](https://github.com/Blackwall-xs/blackwall-core/issues/744)); a missing or
malformed document leaves `audio.present` false.

**The audio sync quality rule.** Audio that is present can still be out of step
with the picture or starve every few frames, so `audio_present` does not stop
at presence when the `audio` object carries the AV-sync quality members (issue
[#948](https://github.com/Blackwall-xs/blackwall-core/issues/948)). When the
object carries `within_budget`, `failure_count`, `underrun_events` and
`overrun_events` (and optionally `worst_drift_samples`), the criterion requires
`audio.within_budget` true and `audio.failure_count` zero, and its detail names
the worst drift and the starvation counts (`underruns`, `overruns`) whether it
passes or fails. A missing, non-boolean `within_budget` or a missing or
invalid failure counter fails the criterion naming the field, and the field
joins the missing-fields union like any other wrong-type field. A legacy record
whose `audio` object carries only `present` keeps the old presence-only pass
and names the absent quality fields in the detail instead of failing; older
records keep parsing. Allowed underruns (a budget above zero) still pass while
`within_budget` is true and `failure_count` is zero. The passing fixture
`tests/fixtures/playability-evidence-pass.json` carries the quality members.

The `input` object may be the `blackwall.input-evidence/1` document the
GameInput shim and the runner produce when `BLACKWALL_INPUT_EVIDENCE` names a
path (issue [#620](https://github.com/Blackwall-xs/blackwall-core/issues/620),
`include/blackwall/input/input_evidence.h`, `src/runtime/input_evidence.cpp`;
switch in [ENV_SWITCHES.md](ENV_SWITCHES.md)). It carries `present` (true when
any of the shim's three virtual devices was connected during the run, so a
title that read nothing still reports input evidence when its device layer
existed, and a run with no device reports false), `counts` per input kind
(`devices_connected`, `polls`, `readings`, `changes`, `disconnects`) and their
`totals`, a bounded ring of the most recent state-change events
(`change_events`: `kind`, `sequence`, `detail`, and the presented frame index
at the read and at the first poll after it, `read_frame` and `consumer_frame`,
the latter `null` until observed), the change-to-consumer latency samples in
presented frames (`latency_samples` and `latency_sample_count`, an empty array
and zero when no change occurred), and `high_water` marks (`presented_frames`,
`changes_recorded`, `events_in_ring`, `ring_capacity`, `max_latency_frames`).
The frame index is the shared present counter the present path publishes, so a
run that presented no frame stamps its change events at frame 0. The verifier
ignores the document's extra members, so the document works as the record's
`input` member. The record is produced on the in-process boot path; in the
child-process boot the guest runs in its own process, so the document reports
no input there. The live session reads the document from the path
`BLACKWALL_INPUT_EVIDENCE` names at run end and folds it into `input` when the
run evidence writer is armed (issue
[#744](https://github.com/Blackwall-xs/blackwall-core/issues/744)).

**The input latency rule.** Input that is present can still be too slow to reach
the consumer, so `input_present` does not stop at presence when the `input`
object also carries `latency_sample_count` and `max_latency_frames` (issue
[#949](https://github.com/Blackwall-xs/blackwall-core/issues/949)). `max_latency_frames`
must not exceed the tier's input latency budget of 2 presented frames
(`kMaxInputLatencyFrames`); the detail names the measured value, the sample
count and the budget whether the criterion passes or fails. When neither field
is present the criterion keeps the legacy presence-only pass and says latency
was not judged; when `latency_sample_count` is 0 it passes as no latency
samples. A wrong value type fails naming the field (`input.latency_sample_count`
or `input.max_latency_frames`, or `input.high_water.max_latency_frames`).

**The save evidence rule.** The optional `save` object is the
`blackwall.save-evidence/1` document of the save evidence producer (issue
[#742](https://github.com/Blackwall-xs/blackwall-core/issues/742)): the
generated redacted `key`, `present`, the write and read-back counts,
`bytes_written`, the monotone `sequence`, `readback_ok` and `restart_ok` (the
restart round-trip verdict), and the additive `restart_scope` (`process` or
`cross_process`) and `ledger_ignored` members of issue
[#835](https://github.com/Blackwall-xs/blackwall-core/issues/835).
`save_present` passes only when `save.present` is true and both
`save.readback_ok` and `save.restart_ok` are true: a blob written by the run
was read back identically, and a fresh save provider opened on the same root
read a previously written blob back byte for byte, in this process or through
the persisted ledger in an earlier process. A record without the member still
parses and fails `save_present`, naming `save.present`, `save.readback_ok` and
`save.restart_ok` as missing fields; a member of the wrong type fails the same
way and never refuses the record.

**The performance budget tiers.** `tier` names one of the two generic
performance budget tiers: `30fps` or `60fps`. Their frame-time, percentile and
rung thresholds are defined by issue
[#567](https://github.com/Blackwall-xs/blackwall-core/issues/567) in the Stage 4
budget tiers of [BENCHMARKS.md](BENCHMARKS.md) section 6.3.1 (`Stage4TierBudgetFor`
in `include/blackwall/bench/targets.h`, merged on `main` as PR #596) and are not
repeated here. The verifier reads the tier ids `30fps` and `60fps` and uses the
nominal rate each one names as its contract. The sustained criterion uses the
tier's nominal rate as its floor and requires the measurement window to be at
least 60 seconds.

**The frame-pacing rule.** The optional `pacing` object carries the run's
frame-period statistics: `p95_us` and `p99_us` (nearest-rank percentiles of the
frame period `cpu_us + gpu_wait_us` in microseconds, the same rule as the frame
statistics of [FRAME_LOG.md](FRAME_LOG.md)), `hitches` (periods strictly over
the log's hitch threshold, 50000 us by default), `frames` and `seconds` (the
sampled window). The criterion compares `pacing.p95_us` and `pacing.p99_us`
against the selected tier's `frame_time_p95_ms` and `frame_time_p99_ms` ceilings
from the same Stage 4 budget tiers of [BENCHMARKS.md](BENCHMARKS.md) section
6.3.1, converted to microseconds. The hitch budget is this bar's own rule: at
most 1 percent of the sampled frames, rounded down (`pacing.frames / 100`), so
a 3600-frame sample allows 36 hitches. Issue #952 adds the optional
`pacing.gpu_p95_us` member (a non-negative whole number of microseconds): when
present it must not exceed the tier's `gpu_time_p95_ms` ceiling converted to
microseconds, and a record without it keeps the earlier verdict. A record
without `pacing` still parses and fails `frame_pacing`, naming `pacing.p95_us`,
`pacing.p99_us`, `pacing.hitches`, `pacing.frames` and `pacing.seconds` as
missing; a pacing field of the wrong type or an invalid value (zero frames,
non-positive seconds, fractional counts, hitches over frames) fails the same
way.

**The boot report.** The `boot_report` object is the boot-wide report under the
`blackwall.boot-report/1` schema of
[LAUNCHER_REQUIREMENTS.md](LAUNCHER_REQUIREMENTS.md) section 4 (issue
[#569](https://github.com/Blackwall-xs/blackwall-core/issues/569)). Its schema
tag is checked as its own tag; a record under any tag other than
`blackwall.boot-report/1` is refused.

**The child-process run-state page.** A child boot cannot query the child's
shim in-process, so the parent creates one named shared page for the run and
passes its name in the child environment (`BLACKWALL_CHILD_RUN_STATE`, issue
[#747](https://github.com/Blackwall-xs/blackwall-core/issues/747)). The child
shim marks the page ready at module load and publishes frames presented, frames
refused and the last present tick there; the parent polls it in its frame-stall
watchdog thread, so `BLACKWALL_FRAME_STALL_MS` covers a child boot as well as an
in-process one, and reads it at child exit to fill `frames_presented` and
`frames_refused` of the boot report. A page the child never marked ready is
reported absent (`[Blackwall][child-run-state] present=no`) and the frames stay
zero; a child that loaded the shim and presented nothing reports a ready page
with zero frames. **Issue
[#926](https://github.com/Blackwall-xs/blackwall-core/issues/926)** raises the
page layout to version 3 with the guest input counters (per-kind devices
connected, disconnects, polls, readings, changes, presented frames and changes
recorded) and a fixed save-counter block (generated key, present, write and
read-back counts, bytes written, sequence, read-back and restart verdicts and
ledger-ignored count). The guest input and save paths mirror their counters
into the page whenever it is armed, even when the input or save evidence switch
is unset; a page whose layout version does not match this build reads as absent
and is not mapped by a producer. After reaping the child, the parent maps the
observed exit code to the record's exit class (`clean` for zero,
`guest_exit_nonzero`, `stall` for the stall code while the watchdog switch is
armed, `guest_timeout` for the bounded wait), opens the record the evidence-out
switch names, parses it with the existing JSON parser, replaces an absent or
`unknown` exit class, merges the guest input and save counters into the `input`
and `save` members when the child wrote any, and rewrites the record atomically.
A record that already carries a determined exit class and a child that wrote no
counters are left as they were; a missing, unreadable, malformed or wrong-schema
record is left untouched, with one `[Blackwall][run-evidence] child record not
finalized:` line for a corrupt one. The parent's input and save evidence guards
read the same page snapshot for a child boot, and the in-process record path is
unchanged.

**No title meets this bar yet.** No commercial title boots to a frame on this
runner today (section 1 and issue
[#274](https://github.com/Blackwall-xs/blackwall-core/issues/274)), so the
criteria are the bar a future run is judged against, not a result this
repository has recorded.

## 10. The run evidence verifier (`blackwall_playability_verify`)

Added 2026-12-17 (issue #562). `blackwall_playability_verify` reads one run
evidence record and returns PASS or FAIL per criterion, naming every evidence
field it needed and did not find.

- Header: [`../include/blackwall/bench/playability.h`](../include/blackwall/bench/playability.h)
- Sources: `src/bench/playability.cpp`, `src/bench/playability_verify_main.cpp`
- Tool: `blackwall_playability_verify` (built with the tree)
- Passing fixture: [`../tests/fixtures/playability-evidence-pass.json`](../tests/fixtures/playability-evidence-pass.json)

### 10.1 The run evidence record: `blackwall.playability.evidence/1`

One JSON object per title run, on one host:

| Field | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | `blackwall.playability.evidence/1`; a reader refuses any other value |
| `title_id` | string | The title or synthetic package the run belongs to (required, non-empty) |
| `tier` | string | The selected generic budget tier: `30fps` or `60fps`; an unknown tier id is refused |
| `boot_report` | object | The boot report under `blackwall.boot-report/1`, carrying `schema`, `exit_class`, `frames_presented`, `device_lost` and `fault` (`null`, an empty string or absent when no fault was recorded) |
| `sustained` | object | `presented_fps` and `seconds`: the presented frame rate over the measured window |
| `build` | object | Optional, additive (issue #1105): the configure-time build identity (`commit`, `dirty`, `build_type`, `compiler`, `date`) of the binary that wrote the record; stated by the live writer and read from `boot-report.json` by the directory builder; absent in older records |
| `probe_slots` | array | Optional, additive (issue #1202): a bounded top-N list of the unnamed probe slots a run called, each entry `{descriptor, calls}` where `descriptor` is the mechanical table-position form `<interface>.probe[<slot>]` (for example `device.probe[46]`). Absent when no probe was called, so a run that hit none keeps its earlier record |
| `pacing` | object | Optional frame-period statistics: `p95_us` and `p99_us` (nearest-rank frame-period percentiles in microseconds), `hitches` (periods over the log's hitch threshold), `frames` and `seconds` (the sampled window), and the optional `gpu_p95_us` (nearest-rank p95 per-frame GPU execution time in microseconds, compared against the tier's `gpu_time_p95_ms` ceiling when present). Older records without it still parse and fail `frame_pacing` with the missing fields named, and a record without `gpu_p95_us` keeps its earlier verdict |
| `input` | object | `present`: whether input evidence was recorded; may be the `blackwall.input-evidence/1` document above |
| `audio` | object | `present`: whether audio evidence was recorded; may be the `blackwall.av-sync.evidence/1` document above. When it also carries the AV-sync quality members (`within_budget`, `failure_count`, `underrun_events`, `overrun_events` and optionally `worst_drift_samples`), `audio_present` requires `within_budget` true and `failure_count` zero and names the worst drift and the starvation counts in its detail; a legacy record with only `present` passes on presence and names the absent quality fields in the detail |
| `save` | object | The `blackwall.save-evidence/1` document of the save evidence producer: generated redacted `key`, `present`, `write_count`, `readback_count`, `bytes_written`, `sequence`, `readback_ok` and `restart_ok` (the restart round-trip verdict). Older records without the member still parse and fail `save_present` naming those fields |
| `memory` | object | `measured`, `peak_commit_bytes`, `budget_bytes` and `budget_status` for the run, plus the optional memory budget metrics of issue #582 when the writer or the artifact has them: current and peak `rss_bytes`, `peak_rss_bytes`, `commit_bytes`, `tracked_gpu_bytes`, `peak_tracked_gpu_bytes`, the generic VRAM-band `band`, the three band ceilings (`rss_limit_bytes`, `commit_limit_bytes`, `gpu_limit_bytes`), the per-metric statuses (`rss_status`, `commit_status`, `gpu_status`, each emitted only when its metric has a reading) and the overall `budget_status` (the worst emitted status); and, in a live session or a directory build with at least two memory samples, a `growth` object (`samples`, `growth_detected`, `rss_drift_bytes`, `commit_drift_bytes`, `gpu_drift_bytes`, and for a directory-built object from `memory.json` also `window_seconds`). The band and statuses describe the generic policy of [BENCHMARKS.md](BENCHMARKS.md) section 1.5. `memory_headroom` reads `peak_commit_bytes` against `budget_bytes`, requires `budget_status` (`pass` and `warn` pass, `fail` fails, and a missing or unknown status fails naming `memory.budget_status`), fails when `growth.growth_detected` is true at `growth.samples` of at least 3, and requires `growth.samples` and `growth.growth_detected` when `sustained.seconds` is longer than 300 s; a shorter run may omit `growth`. An older record without `budget_status` still parses and fails `memory_headroom` naming `memory.budget_status` |

The passing fixture is an example record; it holds generic values only. It
carries `memory.budget_status: "pass"`, `memory.band: "10to16gib"` and no
`memory.growth` object because its sustained window is 60 s, below the 300 s
long-run threshold. Unknown members are ignored, so a newer writer still opens
on an older tool. A field of the wrong type is reported as a missing or invalid
field and fails its criterion. The `frame_pacing` criterion slice of issue #741
landed before this `memory_headroom` growth slice in `src/bench/playability.cpp`.

### 10.2 Running it and exit codes

```
build/blackwall_playability_verify evidence.json
build/blackwall_playability_verify evidence.json --json verdict.json
```

The tool prints one `criterion: PASS - detail` or `criterion: FAIL - detail`
line per criterion, a `missing: <field path>` line under each criterion before
`evidence_completeness` that lacked one, a union `missing fields:` line when
any field is missing, and a `summary:` line. The `evidence_completeness` row
names its missing fields in its own detail line rather than a `missing:` line
under it. `--json PATH` also writes the verdict under the
`blackwall.playability.verdict/1` schema (`-` for stdout); a verdict file that
cannot be written is exit status `3`.

| Exit status | Meaning |
| :--- | :--- |
| `0` | Every criterion passed: the run is playable at the named tier |
| `1` | At least one criterion failed; the verdict names each one and the missing fields |
| `2` | The record was refused: malformed JSON, an unknown evidence schema tag, an unknown boot report schema tag or an unknown tier id |
| `3` | Usage error, the evidence file could not be read, or the `--json` verdict file could not be written |

The verifier is offline and device-free: it reads no title, no package and no
host API. It judges one record; producing that record is section 10.3, and no
recorded commercial title run has been judged by it yet.

### 10.3 Producing the record (`blackwall run-evidence` and the accumulator)

Added 2026-12-17 (issue [#618](https://github.com/Blackwall-xs/blackwall-core/issues/618)).
The record of section 10.1 is written from run artifacts, in two shapes that
share one emitter (`RunEvidenceRecordJson`):

- Header: [`../include/blackwall/runtime/run_evidence.h`](../include/blackwall/runtime/run_evidence.h)
- Sources: `src/runtime/run_evidence.cpp` (the accumulator, the directory builder and the CLI), `src/gpu/present_pacing.cpp` (the frame feed)
- CLI: `blackwall run-evidence <dir> --tier 30fps|60fps --out PATH [--json]`, wired in `src/main.cpp`
- Tests: `tests/test_run_evidence.cpp` (`test_run_evidence`, `cpu` label)

**The live accumulator.** `RunEvidenceAccumulator` holds what a run measures as
it goes: the peak private commit and working set are the maxima over every host
memory telemetry sample taken, so the peak is monotone and never below a sampled
point; the tracked GPU allocation bytes are sampled from the shared XMem page
registry's GPU-visible ranges beside RSS and commit, and every sample feeds the
constant-memory growth tracker (`MemoryGrowthTracker`, 16 MiB tolerance and at
least 3 samples), which reports `growth_detected` when any series never fell and
rose by more than the tolerance; a record with at least two samples carries the
`growth` object, and a sample that frees allocations clears the flag; the
measured record's band comes from `dedicated_video_memory_bytes` (zero or
unknown selects `under-4gib`), which a live session reads from
`BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES`: the runner publishes the
adapter query's dedicated VRAM when `--evidence-out` is given and the
`d3d12_xs` shim refines it from the adapter it creates the device on before
the first present, so the band follows the selected adapter rather than a
constant; its budget statuses are evaluated at the larger of current and peak
for each metric; the sustained window is a sliding
window over the last 60 s of presented frames fed from the present pacer's own
clock (a refused present is counted and stays out of the window); and the first
presented frame is timed from the run start, the first present slot the pacer
opens. Memory stays bounded at any
frame rate: the retained timestamp buffer holds at most
`kRunEvidenceMaxWindowSamples` timestamps (16,384, which covers 60 s at 273
presented frames per second; 128 KiB), and the frames the cap evicts while they
are still inside the window are counted in a fixed ring of 10 ms time buckets
(6,000 counters at 60 s, 48 KiB). The window start and presented-frame count
are tracked independently of the retained timestamps, so a run faster than 273
presented frames per second still reports the full 60 s window and its real
presented rate, and the accumulator keeps about 176 KiB at any rate and run
length. The process-wide `RunEvidenceSession` arms from
`BLACKWALL_EVIDENCE_OUT` (published by `blackwall boot --evidence-out PATH`,
with `--evidence-tier 30fps|60fps` and `--evidence-memory-budget-bytes N` beside
it; either of those without `--evidence-out` is refused at exit 1; the
`--evidence-out` path also publishes `BLACKWALL_EVIDENCE_DEDICATED_VIDEO_MEMORY_BYTES`
from the adapter query, refined by the shim at device creation), samples
memory on a 100 ms timer along the frame path, and writes the record and logs
one `[Blackwall][run-evidence] wrote record` summary line when it finishes.
With the switch unset no session exists and the run is unchanged (PR class B).
Issue #924 arms the run's own evidence producers beside the record when the
caller named none: for a record at `dir/name.json` the sibling artifacts are
`dir/name.av-sync.json` (the AV-sync producer and the audio fold),
`dir/name.input.json` and `dir/name.save.json`.

**The exit class.** The record's `boot_report.exit_class` is the class the
runner states for the run, from the vocabulary in
`include/blackwall/runtime/run_evidence.h`: `clean` only when the guest exited
with code 0 and no device removal was recorded, `guest_exit_nonzero` for a
non-zero in-process or child-process guest exit, `guest_timeout` for the
child-process timeout, `device_lost` when the removal latch recorded a lost
device (issue #837), `boot_error` for any other boot failure, `stall` when the
frame-stall watchdog ended the run (issue #617), `crash` when the crash fault
path ended the run (issue #925), and `unknown` when a session ends without a
class from the runner. The verifier accepts any non-empty class for `boot` and
passes `no_fatal_fault` only for `clean`, so a failed run passes `boot` and
fails `no_fatal_fault` instead of claiming a clean exit. In an in-process run
the present pacer runs in the shim module, which links its own copy of the
writer; the runner publishes the class in the process environment
(`BLACKWALL_EVIDENCE_EXIT_CLASS`) before the shim module unloads, and the
session that holds the measurements reads it at finalization. A session that
observed no frame writes no record.

**Flushing a terminated exit (issue #925).** A path that ends the process
without returning through the runner entry point cannot rely on the shim
unload destructor. `FlushRunEvidenceOnExit` (`include/blackwall/runtime/run_evidence.h`,
`src/runtime/run_evidence.cpp`) is the one exported entry point for those
paths: it takes a `RunEvidenceExitFlush` carrying the supplied exit class, the
observed presented frame count, an optional memory sample and an optional
fault line, folds the frame count into the live accumulator (raising it to the
observation, never lowering it), records the supplied memory sample, and
finalizes the process-wide session through the same writer as `Finish`. It is
idempotent with `Finish`: whichever runs first writes the record and logs one
summary line, and the other only answers whether the record reached the file,
so a run writes one record. `src/runtime/emulator.cpp` calls it before
termination from the frame-stall watchdog hook (in-process class `stall` with
the shared page frame count, and the child stall hook with the child run-state
snapshot), from the off-thread frame-cap monitor (class `clean` with the capped
frame count), and `src/shims/d3d12_xs_shim.cpp` calls it from the child
frame-cap stop before `TerminateProcess` (class `clean` with the capped frame
count). `src/runtime/crash_report.cpp` calls it after the
`blackwall.crash-evidence/1` record is written, naming class `crash` and the
fault line (`crash <exception name> (0x<code>) phase=<phase>`); the call is
skipped entirely while `BLACKWALL_EVIDENCE_OUT` is unset so the allocation-free
fault path is unchanged. With the evidence writer unset every flush is inert.

**The offline builder.** `BuildRunEvidenceRecordFromDirectory` reads one run
evidence directory. Every artifact is required; a missing or malformed artifact
is refused with its file name and the criterion it feeds, and no field is
zero-filled or invented:

| Artifact | Schema tag | Feeds |
| :--- | :--- | :--- |
| `run.json` | `blackwall.run-evidence-dir/1` (`title_id`) | `evidence_completeness` |
| `boot-report.json` | `blackwall.boot-report/1` | `boot`, `first_frame`, `no_fatal_fault` |
| `frame-log.txt` | the frame log of [FRAME_LOG.md](FRAME_LOG.md) | `sustained_frame_rate` (presented frames over the summed frame periods) and `frame_pacing` (period statistics when the log has frame records; `pacing` stays absent for a log with none) |
| `av-sync.json` | `blackwall.av-sync.evidence/1` | `audio_present` (passed through whole as `audio`; the live AV-sync producer writes it when a boot presented a frame or fed an audio pass, and `--run-dir` arms the switch to this file unless the caller named a path (issue #923); absent means audio absence) |
| `input.json` | `blackwall.input-evidence/1` (`present`) | `input_present` (passed through whole as `input`) |
| `save.json` | `blackwall.save-evidence/1` (`key`, `present`, `write_count`, `readback_count`, `bytes_written`, `sequence`, `readback_ok`, `restart_ok`, optional `restart_scope`, optional `ledger_ignored`) | `save_present` (passed through whole as `save`) |
| `memory.json` | `blackwall.run-memory/1` (`measured`, `peak_commit_bytes`, `budget_bytes`, and optional `rss_bytes`, `peak_rss_bytes`, `commit_bytes`, `tracked_gpu_bytes`, `peak_tracked_gpu_bytes`, `dedicated_video_memory_bytes`, optional `growth`) | `memory_headroom`, the memory budget metrics and the band status of [BENCHMARKS.md](BENCHMARKS.md) section 1.5; the optional `growth` object (`samples`, `growth_detected`, `rss_drift_bytes`, `commit_drift_bytes`, `gpu_drift_bytes`, `window_seconds`) is carried into the record's `memory.growth`, so a directory record with at least two memory samples carries the growth verdict and one with a single sample omits it |

**The save evidence producer.** With `BLACKWALL_SAVE_EVIDENCE_OUT` set to a
path, the save shim (`src/shims/xgameruntime_shim.cpp`) counts every committed
blob write, its bytes and every successful blob read-back in a process-shared
page (`include/blackwall/runtime/save_evidence.h`, implemented in
`src/runtime/save_roots.cpp`), and the runner writes one
`blackwall.save-evidence/1` document there at run end plus one
`[Blackwall][save-evidence]` stats line. The document carries a generated,
redacted key (16 lowercase hex digits of a 64-bit FNV-1a digest of the first
configuration id opened, never the id, a title name or a user path), `present`,
the counts, the monotone `sequence`, `readback_ok` when a blob read back matched
the bytes recorded for the same root, container and blob, `restart_ok` when a
fresh provider opened on the same root read back a blob written in an earlier
provider session, and the additive `restart_scope` and `ledger_ignored` members.
**The ledger (issue #835).** Beside the save root marker, at the save root path
with the suffix `.blackwall-save-ledger`, the shim keeps one small text ledger
(a `blackwall-save-ledger v1` header and one line per committed blob with the
redacted entry id, content hash, byte count and sequence; no configuration id,
container or blob name, title name, user path or blob bytes). It is written
when a blob is committed, best-effort so a failed write never fails a save
call, and read once per run when a provider opens. An entry not already
recorded by this process is a foreign entry from an earlier process: a
read-back matching it sets `restart_ok` and `restart_scope` `cross_process`,
while a same-process reopen keeps `restart_scope` `process`. A truncated or
malformed ledger is ignored and counted in `ledger_ignored`. With the
switch unset nothing is counted and no document is written; the live run
evidence session folds the shared page in as the record's `save` member only
while the switch is armed.

**The update journal (issue #849).** `XGameSaveSubmitUpdate` writes one small
text journal into the container directory before the first blob replace and
removes it after the last replace and the deletes
(`include/blackwall/runtime/save_journal.h`, `src/runtime/save_journal.cpp`).
The journal is `blackwall-save-journal v1`: an `update-id` line, a `count` line
and one `blob <name hex> <old hash> <new hash>` line per destination in replace
order (then the deletes), with the sanitized destination name hex-encoded and
each hash the 16 lowercase hex digits of the 64-bit FNV-1a digest of the blob
bytes (`absent` for a blob that does not exist). No path, configuration id or
title appears in it. The next provider or container open resolves a journal it
finds: a complete journal is rolled forward (the remaining staged blobs
replace their destinations, then the deletes run), an incomplete journal (a
torn write) is rolled back (the journal and staged files are dropped, every
committed blob stays as it was) and a malformed or unusable journal is
refused; each is counted once in `SnapshotSaveJournal()` (`replayed`,
`rolled_back`, `refused`) and logged once as one `[Blackwall][save-journal]`
line. A clean update leaves no journal file.
`BLACKWALL_SAVE_INTERRUPT_AFTER_PUBLISHED_BLOBS` is the test hook that stops
an update between two replaces.

**The live input, audio and device-lost fold (issue #744).** At session finish
the live writer reads the input evidence document named by
`BLACKWALL_INPUT_EVIDENCE` and the audio evidence document named by
`BLACKWALL_AUDIO_EVIDENCE`. Each is parsed as JSON, its schema tag must be
`blackwall.input-evidence/1` (input) or `blackwall.av-sync.evidence/1` (audio)
and its `present` member must be a boolean; a valid document sets the matching
`present` field and is passed whole into the record's `input` or `audio` member
after re-serialization, so the record never carries malformed JSON. A missing,
unreadable, malformed, wrong-schema or present-less document leaves the member
at its default (`present: false`) and logs one `[Blackwall][run-evidence]` line
naming the switch; the record is still written.

**Folding the run's own sibling artifacts (issue #924).** `blackwall boot
--evidence-out PATH` is one command: when the caller named no audio, input or
save evidence document, the boot publishes the derived sibling paths beside the
record (`PATH` with its extension replaced, so `dir/name.json` gives
`dir/name.av-sync.json`, `dir/name.input.json` and `dir/name.save.json`) to the
AV-sync producer switch (`BLACKWALL_AV_SYNC_EVIDENCE`), the audio fold switch
(`BLACKWALL_AUDIO_EVIDENCE`), `BLACKWALL_INPUT_EVIDENCE` and
`BLACKWALL_SAVE_EVIDENCE_OUT` before the guest and the shim modules start. The
publication runs inside the boot-mode environment guard, which snapshots those
switches first and restores them when the boot returns, so a second boot in the
same process never inherits the derived paths. An explicit caller value wins:
a named document path is kept and written, nothing appears under the derived
sibling name, and when the caller names only one of the AV-sync producer and
the audio fold path, the other follows that explicit path. At `Finish` the live
session folds the document named by the explicit switch, or the sibling
artifact beside the record when the switch is unset or already restored, parses
it under the same schema and `present` check as issue #744, and passes it whole
into the `input` or `audio` member. A derived document that is absent (no audio
pass and no presented frame, or no input event) logs one
`[Blackwall][run-evidence] <switch> not folded: document is missing or
unreadable` line, leaves its member at `present: false`, and the record is
still written; the verifier then fails `audio_present` or `input_present`
naming the absence. Verified in `test_run_evidence` (sibling path derivation,
the arming helper with unset, explicit and empty paths, and the live session
folding derived siblings, explicit paths winning and absent siblings leaving
the record written) and `test_boot_report` (an in-process synthetic probe boot
with only --evidence-out, a gamepad reading and audio passes folding both
documents present true, explicit caller document paths kept with no derived
siblings written, a boot with no audio pass and no input event writing the
record and failing both criteria naming the absence, and the derived switches
restored between in-process boots for an unset caller and a caller sentinel).

The device-lost trap callback
and the present path's device-removal HRESULT check record a process-wide flag
and the first fault line in one page every module of the process maps (keyed by
the process id), and `RunEvidenceSession::Finish` folds them into
`boot_report.device_lost` and `boot_report.fault`; the runner also passes the
boot report's device-lost flag and fault line into `Finish`. Since issue #837
the shim's removal latch also publishes the first removal reason from every
failure report (present, fence, submit, draw and diagnostics) into its own
shared page, the runner reads it at boot end to fill `device_lost` and
`device_lost_reason` with the mapped reason without the opt-in debug-print
trap, and a lost device publishes the `device_lost` exit class. With the evidence
writer unset the flag is inert, the page is never mapped and the record is the
one it was. Since issue #1194 the committed, placed, reserved and address-slot
resource creations latch a non-zero removal reason from their failure paths
through that same helper: one `GetDeviceRemovedReason()` query on the failed
call, one log line naming the call, the result code and the removal code, and
one counted failure on the `[STATS]` line as `res_create_failures=` and
`res_create_removals=`; a successful creation makes no extra device call.

Every schema tag above is indexed in [SCHEMAS.md](SCHEMAS.md) section 4 with
its producer, reader and first-member rule, beside every other versioned
schema tag the runner emits.

A `memory.json` with `measured: false` carries neither a peak nor a budget, and
the verifier then names both missing fields. A measured `memory.json` that
predates issue #582 carries only `peak_commit_bytes` and `budget_bytes`: the
builder then emits no `rss_status` or `gpu_status` for the absent metrics and
computes `budget_status` from the metrics it has, so an absent metric is never
reported as a pass. The produced document carries the
title id and the runner's own measurements only: no path, no directory separator
and no address, and a path-like title id is refused before anything is written.

**Running the builder and exit codes.**

```
build/blackwall run-evidence <dir> --tier 60fps --out evidence.json [--json]
```

It prints one `[run-evidence] wrote <out> title_id=<id> tier=<tier>` line, and
`--json` also prints the record. Exit status `0` written, `1` usage error, `2`
the input directory is missing or an artifact is missing or malformed (the error
names the artifact and the criterion), `3` the output file could not be written.

**Emitting the directory from one boot (`--run-dir DIR`).** Added 2026-12-19
(issue [#836](https://github.com/Blackwall-xs/blackwall-core/issues/836)).
`blackwall boot <package_dir> --run-dir DIR` is an opt-in class B flag (off by
default). It creates `DIR` and writes the artifacts one boot produced under
the builder's exact names: `run.json` (`blackwall.run-evidence-dir/1` carrying
only `schema` and `title_id`), `boot-report.json` (the boot report, written by
the boot report guard whenever `--report` did not take another path),
`frame-log.txt` (the frame log armed for the boot), `input.json`, `save.json`
and `memory.json` (`blackwall.run-memory/1` from the run's host memory
measurement and the generic VRAM-band commit ceiling when no budget was
stated). Issue #935 samples process memory on a bounded timer through the boot
at the live accumulator's cadence (`kRunEvidenceMemorySampleIntervalUs`) into
the constant-memory growth tracker; when at least two samples exist the
memory document carries an optional `growth` object (`samples`,
`growth_detected`, `rss_drift_bytes`, `commit_drift_bytes`, `gpu_drift_bytes`
and `window_seconds`), and fewer than two samples omit it so a single-sample
document keeps the shape it had. The offline builder parses that object and
carries it into the record's `memory.growth`, where `memory_headroom` judges
the growth verdict; a detected drift at three or more samples fails the
criterion naming `memory.growth.samples` and `memory.growth.growth_detected`. No emitted document carries a path, a directory separator or a title
name beyond the title id contract. Issue #923 arms the live AV-sync producer
into the directory: when `BLACKWALL_AV_SYNC_EVIDENCE` is unset or empty the
boot publishes it to `DIR/av-sync.json` before the guest and the shim modules
start, and the boot-mode environment guard restores the caller's value when
the boot returns so a second boot in the same process never inherits the first
boot's path. An explicit caller value wins: that path receives the document
and the run directory keeps the named skip line. At run end the audio document
is finished before the run-directory guard counts artifacts, so an in-process
boot with at least one presented frame or audio pass writes `av-sync.json`
with schema `blackwall.av-sync.evidence/1` and `present: true`, logs
`[Blackwall][run-evidence-dir] av-sync.json present` and
`artifacts=7/7`, and the builder folds the document whole into the record's
`audio` member with `audio_present` passing. A boot with neither a frame nor
an audio pass leaves the file absent and logs one named
`[Blackwall][run-evidence-dir] skipped av-sync.json
reason=no-audio-evidence-document (criterion: audio_present)` line; the
builder accepts the directory with audio evidence absent (the record's `audio`
member states `present: false` and the verifier fails `audio_present` naming
it). In child-process mode the child shim inherits the path and its periodic
checkpoints are the evidence, because the parent process observed no events of
its own. The emitter logs one `[Blackwall][run-evidence-dir] artifacts=N/7`
summary line. With `--run-dir` absent no directory or file is created and the
boot is the one it was before. Verified in `test_run_evidence` (the run
manifest and memory documents, the absent audio directory accepted as audio
absence) and `test_boot_report` (a synthetic boot with `--run-dir` through the
built runner producing all seven artifacts with the live AV-sync document, an
explicit caller path winning while the directory keeps the skip line, a
`silent_probe` boot with no frame or audio pass keeping the skip line, the
switch restored between in-process boots, every artifact parsed with no path
or title name beyond the title id, `blackwall run-evidence` accepting the
directory and its record failing only the criteria the synthetic run did not
satisfy, and the flag absent creating nothing); `test_audio_video_sync` covers
the switch arming helper and the armed no-event skip.

**Honest gaps.** The evidence is produced, not yet a playable run: no
commercial title has written an evidence record, so the passing fixtures and
the synthetic 60 s accumulator run are the only records judged so far. The
offline directory builder reads the optional `growth` object of one memory
document and carries it into the record rather than sampling a series itself,
so a directory record whose memory document holds fewer than two samples still
fails `memory_headroom` naming `memory.growth` when its sustained window is
longer than 300 s; a boot with at least two samples (the bounded timer starts
at the first sample and takes at least one more at finish) carries the growth
object. The live
session fills `boot_report` with the fields the runner states: the exit class
comes from the runner as above, so a non-zero guest exit is recorded
`guest_exit_nonzero` and fails `no_fatal_fault`, until the boot report of issue
#569 lands. On a Vulkan or otherwise unknown adapter the shim publishes no dedicated VRAM,
so the live record's band stays `under-4gib`. A live record states device loss
and a fault line only when the device-lost trap, the present path, the removal
latch or the runner observed them, and folds input or audio evidence from the
explicit switch or, when it is unset, from the sibling artifact beside the
`--evidence-out` record (issue #924). A run with `--evidence-out` and no
explicit document switch whose derived document is absent still states
`input.present: false` and `audio.present: false` and fails those criteria
rather than inventing them.
The audio document is written by the live AV-sync producer, armed from
`--run-dir` or an explicit caller path, and is fed by the present pacer, the
null XAudio2 output and the guest XAudio2 output path (issue #933): a guest
engine on the real output engine reports its active source voice format once
and the frames queued at the guest submission boundary once per host processing
pass, while an engine that fell back to the silent output engine registers no
guest feed because that engine feeds the accumulator itself, and the first
output path that reports a pass owns the feed so the null output and guest
paths never record the same pass twice; a caller path for
`BLACKWALL_AV_SYNC_EVIDENCE` leaves the run directory's
`av-sync.json` absent with the named skip line, and a child-process directory
carries the child's periodic checkpoint rather than a final summary. In child-process mode the record
is written inside the guest process when the shim unloads with `exit_class`
`unknown`, and the parent finalizes it after the child is reaped with the
observed exit class and the guest input and save counters of the run-state page
(issue #926). The page carries counters only, so a merged `input` document keeps
an empty change-event ring. A child killed before its shim unloads is covered by
the parent's flush in the child frame-stall hook (issue #925), which writes the
record with the `stall` class and the run-state frame count; a run that crashes
flushes the live session after the crash evidence record is written, with the
`crash` class and the fault line (issue #925); a destructive kill during the
write can still leave a partial file, which the verifier refuses (exit 2). `first_frame_ms` is the accumulator's own
first-frame measurement (first present slot to first presented frame); it is
not a record member, because the record's `first_frame` criterion reads
`boot_report.frames_presented`. The offline builder's `input.json` reads the `blackwall.input-evidence/1`
document the input evidence producer of issue #620 writes, and the live session
folds the same document into the record at session finish when the switch names
it. The explicit memory budget is the value
the run or the builder states; the generic VRAM-band policy of issue #582
derives the band and the three ceilings from the adapter's dedicated VRAM
(`dedicated_video_memory_bytes` in a live config or in `memory.json`, absent or
zero meaning the lowest band) and attaches the statuses to every measured
record. The offline builder computes the band and statuses from the optional
byte fields when present and carries the optional `growth` object of
`memory.json` (issue #935), which the run-directory emitter writes from its
bounded memory timer when at least two samples exist. The offline
builder derives `pacing` from every frame record of `frame-log.txt` (using the
summary's hitch threshold when the log carries one, the 50000 us default
otherwise); the live accumulator derives `pacing` from the periods between its
retained timestamps (the last 60 s or `kRunEvidenceMaxWindowSamples` frames,
whichever is fewer), so its `pacing.frames` can be smaller than the sustained
window's frame count on a run above 273 presented frames per second. No retail
title has written a record, so the pacing criterion is exercised by the
synthetic records and the built fixtures only. The save evidence restart verdict
is judged inside one process by reopening a fresh provider on the same root and
across processes through the persisted ledger beside the save root, exercised
by a simulated second process session in the tests rather than a real two-launch
title round trip, and in a child-process boot the runner's input and save guards read
the guest counters from the child run-state page.

### 10.4 Child guest job containment (issue #1228)

Every child guest process the bounded boot starts is created suspended with
`CREATE_SUSPENDED`, assigned to a Win32 Job Object configured with
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, and then resumed. The job handle stays
open for the child's lifetime. A forced kill terminates the job (and with it
the child tree), and closing the job handle when the runner exits terminates
any process still assigned to it, so a child cannot outlive the runner.

The setup has three named stages: `create`, `configure` and `assign`. When a
stage fails the boot does not ignore it: it writes one named refusal line to
the boot log (part of the run evidence) and resumes the child on the bounded
fallback path without job containment, so the child exit code and the existing
evidence layout stay unchanged. The line has the form
`[Blackwall][child-job] skipped reason=child-job-containment-refused
stage=<stage> error=<code>`, and `BoundedBootOutcome` carries the additive
`job_contained` and `job_containment_refusal` fields for the same answer. The
device-free evidence is `tests/test_child_run_state.cpp` (job close kills a
sleeping child, a normal child keeps its exit code and log, the bounded-boot
timeout kills and reaps its child, and an armed setup failure names the
refusal in the boot log while keeping the exit code).

### 10.5 XDisplay Capture screenshot (issue #1227)

The XDisplay Capture table (`{A4F1AEE2}` and its `{22E672D7}` interface) now
answers its three slots instead of the old unimplemented refusal. Slot 3 takes
an optional capture name and asks the d3d12_xs shim to read back the last
presented back buffer; slot 4 returns the size of the written image path and
slot 5 copies that path out. The shim keeps the last presented back buffer
pointer beside the frame log, copies it into a bounded staging readback, turns
the readback into one bottom-up 24-bit BMP image and writes a small text
capture record (schema `blackwall-xdisplay-capture v1`, with the image name,
dimensions, pixel format, byte size and presented frame number) into the run
directory beside `BLACKWALL_FRAME_LOG_PATH`. No user path and no title name is
written to the record.

The image cap is 16 MiB over the whole file (`kScreenshotMaxImageBytes`), the
readback is bounded to 64 MiB, and supported back-buffer formats are
`R8G8B8A8_UNORM` (and its sRGB alias) and `B8G8R8A8_UNORM` (and its sRGB
alias). Every refusal fails closed, writes nothing and records a named reason in
the `[Blackwall][xdisplay-capture] refused reason=<name>` line: `no-swapchain-yet`
when no swap chain has presented a frame (or the shim bridge is not loaded),
`unsupported-format` for a pixel format outside the two supported families,
`oversize` when the image or readback crosses its cap, `no-run-directory` when
no frame log path names the run directory, `readback-failed` when the staging
copy or fence wait fails, and `write-failed` when either output file cannot be
written. With no capture requested the present path keeps its allocation count:
recording the presented back buffer moves only pointers and their reference
counts. The device-free formatter and WARP present-path evidence is in
`tests/test_d3d12_xs_abi.cpp`, and the no-bridge Capture slot refusal and zero
written files are checked in `tests/test_xgameruntime_abi.cpp`.

### 10.6 Unnamed probe slot naming and the probe list (issue #1202)

Every unnamed probe slot of the device, command-list, DMA command-list and DXGI
device vtable maps now carries a stable mechanical descriptor derived from its
table position, `<interface>.probe[<slot>]` (for example `device.probe[46]`,
`command_list.probe[88]`, `dma_command_list.probe[7]` and
`dxgi_device.probe[8]`). It names no console method and is computed by
`MakeVtableProbeDescriptor` in
[`../include/blackwall/gpu/d3d12_xs_vtable_map.h`](../include/blackwall/gpu/d3d12_xs_vtable_map.h)
from the interface token and the slot index. The wired slots keep their method
names, the unnamed refusal answer stays `E_NOTIMPL`, and the per-slot telemetry
counters are unchanged. `VtableSlotInfo::Name()` answers the descriptor for a
probe slot and the method name for a wired slot, so the exported slot map
(`D3D12XboxGetVtableSlotMap`) names every entry.

When at least one probe was called, the run evidence and the boot report carry a
bounded top-N list (`kVtableProbeSlotTopN`, 8 entries) built by
`BuildVtableProbeSlotTopN`: zero counts are dropped, entries are ordered by call
count descending and then by interface kind and slot ascending, and each entry
is `{descriptor, calls}`. The boot report writes the additive `probe_slots`
array and the run evidence record carries the same list; a run that called no
probe writes no member and keeps its earlier document. The live reader asks the
loaded `d3d12_xs` shim through `D3D12XboxGetVtableSlotTelemetry`, so no shim
loaded (the child path, or a boot that never loaded it) leaves the list empty.

## 11. Win32 file writes: per-user save root and IO journal (issue #1151)

A title that saves through the Win32 file APIs instead of the XGameSave API
previously wrote onto the mapped package path. With the class B switch
`BLACKWALL_WIN32_WRITE_SAVE_ROOT=1` (exact `1`, off by default; any other value
or unset leaves every open unchanged and moves no counter), a title write open
through `CreateFileW` or `CreateFile2` whose translated host path falls under the
published package root `BLACKWALL_PACKAGE_ROOT` is opened under the per-user save
root of the configured user (`BLACKWALL_USER_XUID`, the default signed-in user
when unset) under the configuration id `BLACKWALL_TITLE_ID` (sanitized, `win32`
when unset), keeping the tail below the package root. A write open is an access
mask with a write or append bit, or a creation disposition that creates or
overwrites. A read of an existing save is not a write open and keeps the current
path translation.

Every redirected open, the byte count of each write (through the `WriteFile`
hook) and the close (through the `CloseHandle` hook) are appended as one line
each to `.bwsave-io-journal` in that save root (`blackwall-save-io-journal v1`).
The relative path is hex-encoded, so the journal carries no absolute path and no
user folder, and the journal name is save metadata hidden from enumeration, the
quota, the migration and the debris sweep. `SnapshotSaveJournal()` reports
`io_redirected`, `io_refused`, `io_writes` and `io_closes`. A write path under
the package root whose tail is malformed or whose save destination directory
cannot be created leaves the open unchanged and counts a refusal.

The switch rows live in `docs/ENV_SWITCHES.md`, `src/runtime/settings_catalog.cpp`,
`tests/test_settings_catalog.cpp` and `WarmEnvSwitchClassifications`
(runtime-only). The device-free evidence is `tests/test_save_roots.cpp` (a write
open on a synthetic mounted package path lands under the per-user save root, the
journal records the open, the write and the close, a read-only open of an
existing save keeps the current translation, a non-writable root and a malformed
tail each leave the open unchanged and count a refusal, and the switch off
leaves the write on the package path) and `tests/test_save_journal.cpp`.
