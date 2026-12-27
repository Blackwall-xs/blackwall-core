# Doc notes for issue 1206

[[entry]]
title = coherence: return counted upload bytes when a streamed texture is released mid-read
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-d
order = 1206
text <<BLACKWALL_TEXT
- [x] **coherence: return counted upload bytes when a streamed texture is released mid-read ([Issue #1206](https://github.com/Blackwall-xs/blackwall-core/issues/1206), `n/coherence-upload-byte-give-back`):** the runner counts the upload bytes a frame hands to the upload queue and every consumption decision reads that count, so a streamed texture whose counted bytes stayed on the queue after its resource was released while a read of it was still in flight inflated the count until the next frame drain and the per-frame cap, the streaming pressure and the commit valve saw pressure that was not there. `blackwall::gpu::UploadByteGiveBack` (`include/blackwall/gpu/coherence.h`, `src/gpu/coherence.cpp`) keeps a per-texture counted-bytes record in an injected `CountedUploadStore` (`CountedUploadRecord` carries the counted bytes, the reads still in flight and the released flag): `Charge` adds a texture's upload bytes to the queue's counted bytes, `BeginRead` and `CompleteRead` follow the reads (the read that leaves none in flight lets the texture's bytes leave the queue, which is a drain, never a give-back), `RollFrame` starts the next frame at zero while the records stay for the reads still in flight, and `Release` is the give-back: a texture released while a read of it is still in flight returns its remaining counted bytes to the queue, clamped to the bytes the queue holds so the queue never goes negative; a double release, a release with no read in flight and an id the store does not hold all return zero and move no give-back counter. `TexturePoolAllocator::SetUploadByteLedger` binds the ledger to the texture release path: every placement `Free` or `Evict` releases is handed to the ledger after the pool lock drops, and with no ledger bound the release path is exactly what it was. `MemoryTelemetry` gains `upload_bytes_returned` and `upload_release_returns` (`include/blackwall/runtime/memory_telemetry.h`), `SampleMemoryTelemetry` samples the process-wide `SampleUploadByteGiveBackTotals`, and `FormatMemoryTelemetry` appends ` upload_bytes_returned=N upload_release_returns=M` to the `[STATS]` line fragment only once a give-back returned bytes, so a run with no give-back prints the line it printed before. PR class C: no switch, no settings catalog row, no warm cache row and no new CTest target, so the tree stays at 260/260 Windows CTest targets, 275 managed targets and 468/468 opcodes. `tests/test_coherence.cpp` adds three device-free cases with an injected store: a texture released mid-read returns exactly its counted bytes once with a double release returning nothing, the give-back clamps when the queue is short and never underflows, a read that completes with no release drains its bytes with no give-back counted, and the counters reach the memory telemetry and the stats line; a texture pool release hands its placement to the bound ledger and a pool with no ledger leaves the counted bytes where they were. Local Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` built clean; `test_coherence`, `test_i406_texture_pressure`, `test_i451_texture_pressure_wiring` and `test_i408_hardening` passed 4/4 and the full CTest suite was left to CI; `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7` pass. Phase D stays 100% (15.0% weighted) and Total AAA Title Readiness stays 100.0%. *Honest gaps:* the shim's texture upload path does not charge or release the ledger yet, so the live counters stay zero until that caller is wired in a later shim change; the evidence is the device-free tests and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Issue #1206: return counted upload bytes when a streamed texture is released mid-read
doc = docs/HANDOFF.md
section = handoff/milestones
order = 1206
text <<BLACKWALL_TEXT
* **Issue #1206 (`n/coherence-upload-byte-give-back`):** `blackwall::gpu::UploadByteGiveBack` (`include/blackwall/gpu/coherence.h`, `src/gpu/coherence.cpp`) records each texture's counted upload bytes in an injected `CountedUploadStore` (`CountedUploadRecord`: counted bytes, reads in flight, released), and `Release` returns the remaining counted bytes to the upload queue when a read of the texture is still in flight, clamped so the queue never goes negative; a double release and a release with no read in flight return nothing. `TexturePoolAllocator::SetUploadByteLedger` binds the ledger to the texture release path (`Free` and `Evict` hand each released id to the ledger after the pool lock drops). `MemoryTelemetry` gains `upload_bytes_returned` and `upload_release_returns`, sampled from `SampleUploadByteGiveBackTotals`, and `FormatMemoryTelemetry` prints them on the `[STATS]` line only when a give-back returned bytes. No switch and no new CTest target: 260/260 Windows CTest targets. Covered in `tests/test_coherence.cpp`; `test_coherence`, `test_i406_texture_pressure`, `test_i451_texture_pressure_wiring` and `test_i408_hardening` passed 4/4 in a clean local Release build and the full suite was left to CI. Phase D stays 100% (15.0% weighted) and Total AAA Title Readiness stays 100.0%. The shim's upload path does not charge or release the ledger yet and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = 2026-12-26 (Session, n/coherence-upload-byte-give-back - return counted upload bytes when a streamed texture is released mid-read, issue #1206)
doc = docs/TIER3_PROGRESS.md
section = tier3-progress/track-9
order = 1206
text <<BLACKWALL_TEXT
- **2026-12-26 (Session, `n/coherence-upload-byte-give-back` - return counted upload bytes when a streamed texture is released mid-read, issue `#1206`):** the runner counts the upload bytes a frame hands to the upload queue and every consumption decision reads that count, so a streamed texture whose counted bytes stayed on the queue after its resource was released while a read of it was still in flight inflated the count until the next frame drain. `blackwall::gpu::UploadByteGiveBack` (`include/blackwall/gpu/coherence.h`, `src/gpu/coherence.cpp`) keeps one per-texture counted-bytes record per queue in an injected `CountedUploadStore` (`CountedUploadRecord`: counted bytes, reads in flight, released flag). `Charge` adds a texture's upload bytes to the queue's counted bytes; `BeginRead` and `CompleteRead` follow the reads, and the read that leaves none in flight lets the texture's counted bytes leave the queue as a drain, never a give-back; `RollFrame` starts the next frame at zero while the records stay for reads still in flight. `Release` is the give-back: a texture released while a read of it is still in flight returns its remaining counted bytes to the queue, clamped to the bytes the queue holds so the queue never goes negative, and a double release, a release with no read in flight and an id the store does not hold return zero with no give-back counted. `TexturePoolAllocator::SetUploadByteLedger` binds the ledger to the texture release path: every placement `Free` or `Evict` releases is handed to the ledger after the pool lock drops, and with no ledger bound the release path is unchanged. `MemoryTelemetry` gains `upload_bytes_returned` and `upload_release_returns` (`include/blackwall/runtime/memory_telemetry.h`), `SampleMemoryTelemetry` samples the process-wide `SampleUploadByteGiveBackTotals` (`src/runtime/memory_telemetry.cpp`), and `FormatMemoryTelemetry` appends the two fields to the `[STATS]` line fragment only once a give-back returned bytes so a run with no give-back prints the line it printed before. PR class C: no switch, no settings catalog row, no warm cache row and no new CTest target, so the tree stays at **260/260** Windows CTest targets, 275 managed targets and 468/468 opcodes. Verified in `tests/test_coherence.cpp` (a texture released mid-read returns exactly its counted bytes once, a double release returns nothing, the give-back clamps and the queue never underflows, a completed read drains with no give-back counted, the counters reach the memory telemetry and the stats line, and the texture pool release path hands its placement to a bound ledger). Release MSVC x64 + Ninja build with `-DBLACKWALL_WARNINGS_AS_ERRORS=ON` built clean; `test_coherence`, `test_i406_texture_pressure`, `test_i451_texture_pressure_wiring` and `test_i408_hardening` passed 4/4 and the full CTest suite was left to CI; `python tools/check_test_labels.py`, `python tools/generate_status.py --check` and `python tools/check_gates.py G1 G2 G3 G4 G5 G6 G7` pass. *Honest gaps:* the shim's texture upload path does not charge or release the ledger yet, so the live counters stay zero until that caller lands; the evidence is device-free and no retail title was run.
BLACKWALL_TEXT

[[entry]]
title = Counted upload byte give-back on a mid-read texture release (issue #1206)
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 1206
text <<BLACKWALL_TEXT
## Counted upload byte give-back on a mid-read texture release (issue #1206)

The memory telemetry fragment the `[STATS]` line carries (`FormatMemoryTelemetry`)
gains two fields: `upload_bytes_returned` and `upload_release_returns`. They are
printed only once a texture release returned counted upload bytes to the upload
queue, so a run with no give-back prints the line it printed before.

The figures come from the counted upload byte ledger of the coherence module
(`blackwall::gpu::UploadByteGiveBack`, `include/blackwall/gpu/coherence.h`,
`src/gpu/coherence.cpp`). Each texture's counted upload bytes live in one
`CountedUploadRecord` in an injected `CountedUploadStore`: the bytes the queue
counts for the texture, the reads of it still in flight, and whether its release
already ran. `Charge` adds a texture's upload bytes to the queue, `BeginRead`
and `CompleteRead` follow its reads (the last read to complete lets the
texture's bytes leave the queue as a drain, not a give-back), `RollFrame` starts
the next frame's count at zero while the records stay for reads still in
flight, and `Release` returns the remaining counted bytes to the queue when a
read of the texture is still in flight. The give-back is clamped to the bytes
the queue holds, so the queue never goes negative; a double release, a release
with no read in flight and an unknown id return nothing and count no give-back.

`TexturePoolAllocator::SetUploadByteLedger` binds the ledger to the texture
release path, so every placement `Free` or `Evict` releases is handed to the
ledger after the pool lock drops. With no ledger bound the release path is
unchanged. There is no switch, no settings catalog row and no warm cache row:
the give-back is the correct accounting and adds nothing to the line until a
release returns bytes. `upload_bytes_returned` is the process-wide total of
bytes returned and `upload_release_returns` the number of mid-read releases that
ran the give-back.
BLACKWALL_TEXT
