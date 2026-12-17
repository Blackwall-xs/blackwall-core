# Warm pipeline manifest and offline shader preparation

Issue #532. This document describes the warm pipeline manifest, its verify
mode, the ownership rule, the offline `prepare-shaders` subcommand and the
cache classification of the runner switches.

## What the manifest is

A run with `BLACKWALL_PIPELINE_BOOK` set leaves a pipeline book
(`pipeline-book.jsonl`) and console shader blobs (`shader-<hex>.bin`) in its
cache directory. The per-state driver blob cache writes `psoblob-<hex>.bin`
there, and the lifted DXIL cache writes `<hex>.dxilcache`.

The warm manifest is one versioned text file, `warm-manifest.txt`, in that
same directory. It lists:

- one `b` line per cache artifact, by kind (`shader`, `psoblob` or
  `dxilcache`), the 64-bit identity parsed from its Blackwall-written name,
  a content digest, its size and its file name;
- one `p` line per pipeline the book records, by its pipeline key and a
  content digest over the record's fields and the artifacts it names.

The digest is a 64-bit FNV-1a content digest. It detects truncation, edits
and stale cache files. It is not a signature and makes no security claim.

```
# Blackwall warm pipeline manifest v1
b shader 0000000000001111 9a2c... 8 shader-0000000000001111.bin
p 0000000000001111 3f10... graphics ... 0000000000001111 - ...
# end 5c7e...
```

The first line is the format header, the last line is the body digest over
every line between them. A manifest whose header, trailer or body digest does
not hold is reported as damaged and no entry in it is trusted.

## Ownership rule

The manifest is created only from what Blackwall itself wrote. A file in the
cache directory is covered only when its name is one of the runner's own
cache names: `shader-<16 hex>.bin`, `psoblob-<16 hex>.bin` or
`<16 hex>.dxilcache`. The book, journal and manifest names are Blackwall's
too, but they are bookkeeping and are not listed as artifacts.

Any other file in the directory is ignored, never listed, never hashed into
an entry and never removed. A book record that names a blob outside the
runner's shader blob names, or a blob that is absent, is skipped instead of
being covered.

## Verify mode

Verify reads the manifest, checks its header and body digest, and then:

- every `b` entry is checked against its file: presence, owned name, kind,
  identity, size and content digest;
- every `p` entry is checked against its record fields and the `b` entries
  of the blobs it names.

Verify reports `expected`, `loaded`, `mismatched` and `skipped` counts. A
file that is present with a different size or digest counts as mismatched;
an entry naming a file Blackwall does not own counts as mismatched; an entry
whose file is gone counts as skipped. Verify never deletes or rewrites any
file, owned or foreign, and never opens a file whose name is not a Blackwall
cache artifact name.

Each warm start logs one summary line before any translation:

```
[Blackwall][warmup] warm-start manifest: expected=N loaded=N mismatched=N skipped=N present=yes|no damaged=yes|no
```

## Offline shader preparation

```
blackwall prepare-shaders <book_dir> [--verify] [--workers N] [--wait-ms N] [--dry-run]
```

The subcommand is the pre-run stage a future launcher can call without
launching the title. In its default mode it warms the shader cache from the
book (the same work `warm-pipeline-cache` does for one shard) and then writes
(or refreshes) the warm manifest over what the cache holds. With `--verify`
it translates nothing and only verifies the manifest and the cache.
`--dry-run` plans the warm-up and compiles nothing; it writes no manifest and
the exit reflects the manifest already on disk.

Exit codes:

| Code | Meaning |
| :--- | :--- |
| `0` | Success: the manifest and the cache verified. |
| `1` | Usage error: missing directory or unknown option. |
| `2` | Warm-up or translation failed, or the manifest could not be written. |
| `3` | The manifest is absent or damaged. |
| `4` | At least one entry mismatched: different content, or an unowned name. |
| `5` | At least one entry is missing from the cache. |

One strict summary line is printed on every outcome:

```
[prepare-shaders] result=<word> exit=<code> expected=N loaded=N mismatched=N skipped=N warmed=N failed=N
```

## Cache classification of the runner switches

Every runner switch in `docs/ENV_SWITCHES.md` is classified once in
`include/blackwall/gpu/warm_manifest.h` (`WarmEnvSwitchClassifications`)
as runtime-only or cache-affecting. A cache-affecting switch changes the
identity or the cached bytes of a pipeline or shader: it selects the backend,
the device-class facts, a translator option folded into the lift key, or an
override or fallback source. Every other runner switch is runtime-only and
leaves the cache identity unchanged. The table in `docs/ENV_SWITCHES.md`
lists the cache-affecting names, and `tests/test_i532_warm_manifest` fails
when the classification and the switch table drift apart.

## Limits

- The content digest is integrity evidence against truncation, edits and
  stale entries, not an authentication mechanism.
- Verify reports and never repairs. Rebuilding the manifest with
  `prepare-shaders` is the repair.
- The manifest covers the book, the recorded shader blobs, the per-state
  driver blobs and the lifted DXIL entries in the cache directory. It does
  not cover a title's own package data or a host driver cache.
- No retail title was run; the evidence is the synthetic tests.
