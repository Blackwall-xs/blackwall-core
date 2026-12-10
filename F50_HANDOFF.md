# F50 handoff — Opus / xapu / XAudio2 effects / WASAPI spatial

**Status: incomplete. Do not open a PR or close #180 from this branch as-is.**

Branch: `n/f50-opus-decoder-xapu`
HEAD: `5460700` — "F50 WIP checkpoint: RFC 6716 range coder, CELT tables and CELT decoder"

## Why this stopped

F50 as written asks for a *bit-exact RFC 6716 Opus (CELT + SILK) decoder*. That is
libopus's `celt/` + `silk/` trees — tens of thousands of lines, a research-project
timeline rather than a ~400 LOC ticket like the rest of the Tier 3 tracker.

`CONTRIBUTING.md` section 4 ("Cite, Never Copy") rules out the two things that would
make it tractable:

- No vendoring or porting libopus (`entenc.c`, `celt_decoder.c`, …) into this tree.
- No transcribing third-party code, including line-by-line translation.

So the decoder has to be written from the RFC 6716 prose alone, with no reference
implementation and no conformance vectors (`.bin` is a G1-forbidden extension and CI
is offline). That is what makes this multi-session.

## What is actually done (and is real)

| File | State |
| --- | --- |
| `src/shims/opus_range.cpp/.h` (new) | RFC 6716 §4.1 range decoder — `ec_decode`, `ec_dec_update`, `ec_dec_bit_logp`, `ec_dec_icdf`, `ec_dec_bits`, `ec_dec_uint`, `ec_laplace_decode`, `ec_tell`, `ec_tell_frac` |
| `src/shims/opus_celt_tables.cpp/.h` (new) | Band layout, static allocation vectors, coarse-energy model, overlap window, iCDF tables, derived pulse cache, `V(n,k)` / `RequiredBits` / `DecodePulses` |
| `src/shims/opus_celt.cpp/.h` (rewritten) | CELT layer against the new API: `DecodeFrame`, coarse/fine energy, allocation, PVQ decode, anti-collapse, MDCT synthesis |
| `src/shims/xapu_shim.cpp` | rewired from `DecodeSpectralBands` to `DecodeFrame` |
| `CMakeLists.txt` | new sources added to `xapu` and `test_xapu_opus` |

The library and test target **build clean** (`xapu.dll`, `test_xapu_opus.exe` both link).

## What is NOT done

1. **`tests/test_xapu_opus.cpp` does not compile against the new API.** It still calls
   the removed `DecodeSpectralBands` / `DecodeUniform`. A replacement was written but
   was lost when the worktree was wiped twice; it needs redoing.
2. **SILK is not implemented.** `SynthesizeSilkExcitation` is still the old
   pitch/noise approximation, not an RFC 6716 SILK decoder.
3. **CELT bit-exactness is unverified.** Nothing proves the PVQ/allocation bodies match
   the spec; there are no conformance vectors available.
4. **XAudio2 host effect-chain forwarding** — not started.
5. **WASAPI spatial fallback** — not started.
6. **Docs, gates, PR, merge, issue close** — not done.

## The test-helper problem (important)

The round-trip test needs an encoder that mirrors the decoder. The one written by hand
was wrong, producing these failures:

```
value == values[i] (48 != 63)     <- symbol ordering in the hand-rolled encoder
short_decoder.Exhausted()          <- encoder emitted the wrong stream length
got == bit (0 != 1)                <- bit_logp split inverted
uint_decoder.DecodeUInt(100) == 37 (36 != 37)
```

These are **test-helper bugs, not proven decoder bugs** — but until the round trip is
right, nothing is proven about the decoder either. The real encoder is not a simple
`[low, low+rng)` coder; it uses the carry-propagating `val`/`rng` scheme from the RFC.

**Do not "fix" this by porting `entenc.c`.** That violates section 4. Write it from the
RFC §4.1.4 text, or drop the round-trip test and test the decoder only against
analytically-known bit patterns.

## Branch hygiene warning

The branch is based on `79faccc`, but `origin/main` is now `f57dd23`. Diffing against
current main shows **10 files deleted** that were added after the branch point
(`thread_placement`, `diagnostic_hud`, `dstorage_scheduler`, haptics tests, …).
The branch must be rebased on current `origin/main` before it goes anywhere.

## Suggested next steps

Option A — scope it down and land something honest:

1. Rebase on `origin/main`.
2. Rewrite the tests to cover only the RFC range coder and the table derivations,
   describing them as consistency checks, not conformance claims.
3. Update the `opus_celt.h` banner to state plainly that entropy decoding follows the
   RFC while PVQ/SILK/synthesis are incomplete.
4. PR **without** `Closes #180`; leave the issue open.
5. File the SILK/PVQ work and the XAudio2/WASAPI work as separate issues.

Option B — treat it as an epic and re-plan F50 as several tickets.

Do not attempt a full bit-exact decoder in one session; that path was already tried.

## Worktree note

This worktree (`nuckelavee`) was wiped twice during the session, leaving only `build/`.
`git checkout -- .` restores it. The commit itself is safe in git.
