# Crash evidence classification

Issue #758. `docs/LAUNCHER_REQUIREMENTS.md` CRASH-5 asks for a first-match rule
table over the collected crash evidence, each match carrying a confidence
label. This document is the table. The implementation is
[`include/blackwall/runtime/crash_classification.h`](../include/blackwall/runtime/crash_classification.h)
and
[`src/runtime/crash_classification.cpp`](../src/runtime/crash_classification.cpp),
and `blackwall diagnose` prints the answer beside the verdict.

The table names evidence classes and codes only. It never reads or writes a
title name, a title pattern, a store or a guest address, so one table serves
every run.

## Input

One `CrashClassificationInput` value carries what the runner already records:

| Source | Field | Meaning |
| :--- | :--- | :--- |
| `blackwall.crash-evidence/1` record | `record_present` | True only when the record parsed. |
| `blackwall.crash-evidence/1` record | `record_phase` | `guest` or `unhandled`. |
| `blackwall.crash-evidence/1` record | `record_address_class` | `guest`, `host-module` or `unknown`. |
| `blackwall.crash-evidence/1` record | `record_exception_code` | The recorded exception code text, e.g. `0xc0000005`. |
| Boot report | `boot_exit_class` | `clean`, `guest-fault`, `host-fault`, `guest-exit-nonzero`, `timeout`, `boot-error` or `stall`. |
| Boot report | `fault_class` | `BootFaultClassName`: `access-violation`, `illegal-instruction`, `breakpoint`, `stack-overflow`, `fast-fail`, `other` or `none`. |
| Boot report | `fault_code` | The exception or fault code, 0 when none. |
| Boot report | `exit_code` | The boot's own exit code, 0 when clean or unstarted. |
| Boot report | `memory_class` | `commit-limit` (the commit valve at or over its ceiling), `commit-headroom` (the commit-headroom shed) or empty. |
| Device-lost state | `device_lost` | True when a removal was observed, from the flag, the trap's log line or a removal code. |
| Device-lost state | `device_lost_reason` | `removed`, `hung`, `reset`, `driver-internal-error`, `unknown`, `none` or empty. |
| Unclean-end marker | `unclean_previous_end` | True when the diagnose run read a marker from `BLACKWALL_UNCLEAN_END_DIR` that parsed as `blackwall.unclean-end/1`. |
| Unclean-end marker | `unclean_previous_boot_id` | The marker's `boot_id` token, empty when the marker was malformed or its id was absent. |

The exception codes the table knows are public Windows and DXGI status values:
`0xC0000005` (access violation), `0xC0000017` (no memory), `0xC000012D`
(commitment limit), `0x8007000E` (out of memory) and the four DXGI device
removal codes `0x887A0005`, `0x887A0006`, `0x887A0007` and `0x887A0020`. The
record's code text is read as `0x` hex or plain decimal; anything else reads as
no code.

## Confidence

- **high**: an explicit code, flag or exit class names the class directly.
- **medium**: an adjacent signal names it without the direct code, for example
  the fault class without its code, a removal reason without the flag, a
  bounded-boot timeout, or the commit-headroom shed.
- **low**: a weak or catch-all signal, for example an unknown removal reason
  without the flag, or a fault that none of the named classes owns.

## The ordered table

The first matching row wins. An input that fits two rows answers the earlier
one, so the order is part of the contract.

| # | Class | Confidence | Matches when |
|---:|---|---|---|
| 1 | `device-removed` | high | The device-lost flag is set with a known reason (`removed`, `hung`, `reset`, `driver-internal-error`), or the fault, exit or record code is one of the four DXGI removal codes. |
| 2 | `device-removed` | medium | The device-lost flag is set with any other or empty reason, or a known removal reason is named without the flag. |
| 3 | `device-removed` | low | The device-lost reason is `unknown` without the flag. |
| 4 | `out-of-memory` | high | The fault, exit or record code is `0xC0000017`, `0xC000012D` or `0x8007000E`, or `memory_class` is `commit-limit`. |
| 5 | `out-of-memory` | medium | `memory_class` is `commit-headroom`. |
| 6 | `access-violation` | high | The fault, exit or record code is `0xC0000005`. |
| 7 | `access-violation` | medium | `fault_class` is `access-violation` without the code. |
| 8 | `hang-or-watchdog` | high | `boot_exit_class` is `stall` (the frame-stall watchdog ended the run). |
| 9 | `hang-or-watchdog` | medium | `boot_exit_class` is `timeout` (the bounded boot outlived its limit). |
| 10 | `no-boot` | high | `boot_exit_class` is `boot-error` (the boot did not reach the guest). |
| 11 | `other-fault` | low | The diagnose run read an unclean-end marker from `BLACKWALL_UNCLEAN_END_DIR` that parsed as `blackwall.unclean-end/1`, and no more specific fault matched. |
| 12 | `clean-exit` | high | `boot_exit_class` is `clean` with no record, fault class, code, device loss or memory class. |
| 13 | `other-fault` | low | Any other crash evidence: a record, a fault code, a fault class or a non-clean exit class. |

When no row matches, the answer is class `none` with `matched` false and
confidence low. That is a run that carries no crash evidence at all.

A result carries the class, the confidence and one evidence line naming what
matched, for example `device-lost code 0x887a0005` or `boot class stall`.

## Every matched class (issue #1106)

The first-match members (`matched`, `crash_class`, `confidence`, `evidence`)
are unchanged: they answer the first matching row exactly as before. Beside
them the result carries an additive `events` list of every distinct class the
input matched, in table order. Each event carries `row` (the 1-based row
number in the table above), `class`, `confidence` and `evidence`.

Rules for the list:

- One event per distinct class, using the first (highest-ranked) row that
  matched that class. Rows 1 to 3 all name `device-removed`, so a device-lost
  flag with a known reason gives one event at row 1, not two.
- Rows 1 to 10 name the specific classes. Rows 11 to 13 are fallbacks and only
  produce an event when no specific row matched, so `clean-exit` or the
  catch-all `other-fault` never rides beside a named fault.
- The order is deterministic: table row order, with the legacy alias equal to
  the first event.

For example, a run with device-lost evidence and a terminal guest access
violation returns `crash_class` `device-removed` and two events: row 1
`device-removed` then row 6 `access-violation`.

## The diagnose report

`blackwall diagnose` builds the input from its own run: the parsed crash
evidence record, the bounded boot's exit class, the terminating fault, the
commit lines the run logged and the device-lost state, then calls
`ClassifyCrashEvidence`. The answer is additive in `blackwall.diagnose/1`:

```json
"crash_classification": {
  "class": "access-violation",
  "confidence": "high",
  "evidence": "code 0xc0000005",
  "events": [
    {"row": 6, "class": "access-violation", "confidence": "high", "evidence": "code 0xc0000005"}
  ]
}
```

The Markdown prints the same primary value on the line after the verdict:

```
**Crash class.** `access-violation` (confidence high): code 0xc0000005
```

When more than one row matched, one secondary line lists every event in table
order:

```
**Crash classes.** 2 matched: [row 1] `device-removed` (confidence high): device-lost code 0x887a0005; [row 6] `access-violation` (confidence high): code 0xc0000005
```

The member and the Markdown line are emitted only when a rule matched. A run
that ended clean with no crash evidence matches `clean-exit` in the pure
function, and the report keeps that run's JSON and Markdown byte-identical to
the pre-#758 output by emitting nothing. A malformed record folds nothing, so
the same rule applies and the command still exits 0.

## Offline classification from a saved run directory (issue #1200)

`blackwall diagnose --from-run DIR [--out DIR]` classifies a saved run
directory without booting anything. It reads these artifacts from `DIR`:

| Artifact | File in `DIR` | Required |
| :--- | :--- | :--- |
| Boot report | `boot-report.json` (`blackwall.boot-report/1`) | yes |
| Crash evidence record | `crash-evidence.json`, or the newest `blackwall-crash-evidence-*.json` in `DIR` or `DIR/dumps` | no |
| Unclean-end marker | `blackwall-unclean-end.marker` (`blackwall.unclean-end/1`) | no |
| Run evidence record | `run-evidence.json` or `evidence.json` (`blackwall.playability.evidence/1`) | no |

The offline entry fills the same `CrashClassificationInput` the live path uses,
calls `ClassifyCrashEvidence`, and prints the same `crash_classification` JSON
members (`class`, `confidence`, `evidence`, `events`) and the same Markdown
lines (`**Crash class.**`, `**Crash classes.**`) the live report formats. The
JSON document and Markdown report are written to stdout, and with `--out DIR`
they are also written to `DIR/diagnose.json` and `DIR/diagnose.md`. Unlike the
live path, the offline path prints the `clean-exit` row so a saved clean run
still shows its answer.

A missing boot report, a malformed boot report, a malformed crash evidence
record, a malformed unclean-end marker or a malformed run-evidence record exits
non-zero (`1`) and names the artifact and the reason on stderr. A directory
that exists but holds none of the artifacts above is refused with exit `2`.
The run-evidence record is read additively: its `boot_report.device_lost` flag
fills a device-lost state the boot report did not state, and its `exit_class`
fills an absent boot exit class. A missing optional artifact is never guessed
into evidence.

## What the table does not do

- It does not read a log for a title name, a store, a package or a guest
  address, and it does not keep a per-title rule.
- It does not change the verdict sentence, the ranked findings or the
  `crash_evidence` object.
- It is a deterministic table over recorded fields, not a diagnosis: it names
  the evidence class a launcher can show and a person can check.

## Child guest job containment refusal (issue #1228)

The bounded boot contains every child guest process in a Win32 Job Object with
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`. When the job cannot be created,
configured or assigned, the run does not ignore the miss: it records one named
refusal line in the boot log evidence,

```
[Blackwall][child-job] skipped reason=child-job-containment-refused stage=assign error=5
```

and continues on the bounded fallback path without job containment, so the
child exit code and the existing evidence record layout are unchanged. The
`stage` is `create`, `configure` or `assign`; the refusal is also carried by
the additive `job_containment_refusal` member of the bounded boot outcome. The
refusal is not one of the crash evidence classes in the table above and does
not change the exit class.

## Log redaction rules and the local support bundle (issue #780)

A crash evidence record and a minidump show what a failed run left behind. A
support bundle is the larger set of logs a contributor may hand to a maintainer
with an issue, and it needs a written redaction contract so the hand-over leaks
no user folder name, no secret-shaped value, no bearer token, no email address
and no account id. This section is that contract. The optional offline checker
[`tools/redaction_check.py`](../tools/redaction_check.py) applies the rules and
names every rule it used, and the fixture
[`tests/fixtures/redaction/support-bundle-fixture.log`](../tests/fixtures/redaction/support-bundle-fixture.log)
carries one synthetic value per class. The fixture values are invented for the
test; none is a real credential, mailbox, account or user folder.

### Redaction classes

A matched value is replaced whole with its placeholder: a partial mask (`a***z`)
never appears. On a `key=value` log line the key and separator stay and the
whole value is replaced to the end of the line (a closing quote and anything
after it included), so no tail of a matched value stays behind. Rules run
in the fixed order of this table, a placeholder never matches a rule, and a
second pass over redacted text leaves it unchanged.

| Class | What is hidden | Rule ids | Placeholder |
| :--- | :--- | :--- | :--- |
| `user-folder` | A drive-letter `Users` path (`<drive>:\Users\<name>`), a rooted `Users` or `home` path (`\Users\<name>`, `/Users/<name>`, `/home/<name>`), or a profile environment reference (`%USERPROFILE%`, `%LOCALAPPDATA%`, `%APPDATA%`, `%TEMP%`, `%TMP%`). The path root and the folder name go together. | `user-folder-drive-path`, `user-folder-rooted-path`, `user-folder-env-reference` | `<redacted:user-folder>` |
| `bearer-token` | An `Authorization` bearer or basic header of any scheme-word token length, scheme word and value together, and a JWT-shaped three-part token wherever it appears. | `bearer-header`, `basic-header`, `jwt-token` | `<redacted:bearer-token>` |
| `secret-shaped` | Any value under a key whose name carries a credential word (`password`, `passwd`, `secret`, `token`, `api_key`, `apikey`, `credential`, `authorization`, `private_key`, `signature`), whether or not the value looks like a credential, including an `Authorization` value that is not a bearer or basic header; and any token with one of the public credential prefixes the checker lists itself (`ghp_`, `gho_`, `ghu_`, `ghs_`, `ghr_`, `github_pat_`, `AKIA`, `ASIA`, `sk-`, `xoxb-`, `xoxp-`) and a body of 12 or more characters. | `secret-assignment`, `secret-prefix` | `<redacted:secret-shaped>` |
| `email` | An email address. | `email-address` | `<redacted:email>` |
| `account-id` | Any value under a key that names an account, user id, player id, gamertag, XUID or Live id. | `account-id-field` | `<redacted:account-id>` |

**When unsure, hide more.** Any value under a sensitive key is hidden even when
it reads like ordinary text (`password_hint` or `token`: hide the value). A value
two rules could match takes the earlier rule in the table: an `Authorization`
bearer or basic header is `bearer-token`, while `secret=user@example.invalid`
and `account_token=abc123` are `secret-shaped` because the secret rules come
before the email and account-id rules. Text a rule cannot classify keeps its
bytes; the reviewer reads the report first and drops a line that still looks
personal. The credential prefixes in the table are this project's own short
list; no external pattern list or regex is included.

### Never collected

A bundle never carries a title name or title identifier, title package data, a
guest RVA offset or raw address table, the bytes of any executable, shader or
game file, a host environment dump, or a minidump unless the opt-in dump is
asked for (see the layout below). The evidence records the runner already writes
follow the same rule: `blackwall.crash-evidence/1` carries a phase, exception
code and address class, and never a title name or host user path
(`LAUNCHER_REQUIREMENTS.md` CRASH-4).

### Support bundle layout and caps

A bundle is a local folder with a `manifest.json` at its root and up to three
run folders named `run-1` (newest) through `run-3` (oldest). At most 3 runs are
kept. A file longer than its cap is cut at the cap with the head kept, and the
manifest marks that file `truncated`. Files are added newest run first; a file
that would push the bundle past the total cap is left out and is absent from
the manifest's file list.

| Item | Location | Contents | Cap (bytes) |
| :--- | :--- | :--- | ---: |
| `manifest.json` | bundle root | the `blackwall.support-bundle-manifest/1` document below | 16384 |
| `frame-log.txt` | each run folder | the run's frame log (`FRAME_LOG.md`) after redaction | 2097152 |
| `boot-report.json` | each run folder | the run's `blackwall.boot-report/1` record after redaction | 262144 |
| `diagnose.txt` | each run folder | the run's `blackwall diagnose` readable report after redaction | 262144 |
| `crash-evidence.json` | each run folder | the newest `blackwall.crash-evidence/1` record after redaction | 65536 |
| `crash-report.log` | each run folder | the run's `blackwall-crash-report.log` after redaction | 262144 |
| `minidump.dmp` | each run folder, opt-in only | the newest minidump, present only when the opt-in dump is requested; excluded by default | 67108864 |

The bundle total cap is 4194304 bytes without the dump and 67108864 bytes with
the opt-in dump. The dump is opt-in: it is never included by default, and a
bundle without the dump names no `.dmp` file. Building a bundle is an explicit
local action. Nothing in this contract uploads, posts or opens a network
connection: the folder stays on the local disk and a contributor attaches it by
hand after reading the redaction report. There is no automatic upload.

### `blackwall.support-bundle-manifest/1`

Written at the bundle root (and by the checker with `--manifest-out` for one
file). The `schema` member is always first.

| Member | Type | Meaning |
| :--- | :--- | :--- |
| `schema` | string | Always `blackwall.support-bundle-manifest/1`. |
| `rules_version` | number | The redaction rule set version, `1`. |
| `dump_included` | boolean | True only when the opt-in dump is in the bundle; false otherwise. |
| `files` | array of objects | One entry per file present in the bundle, newest first. Each entry has `name` (relative path, e.g. `run-1/frame-log.txt`), `bytes` (bytes kept), `truncated` (boolean) and `classes_redacted` (object mapping each of the five classes, in class table order, to its replacement count). |

A bundler may add `created_utc` (ISO-8601 UTC) additively. The checker omits it
so one input always renders byte-identical output:

```json
{
  "schema": "blackwall.support-bundle-manifest/1",
  "rules_version": 1,
  "dump_included": false,
  "files": [
    {
      "name": "run-1/frame-log.txt",
      "bytes": 1247,
      "truncated": false,
      "classes_redacted": {
        "user-folder": 2,
        "bearer-token": 3,
        "secret-shaped": 3,
        "email": 1,
        "account-id": 1
      }
    }
  ]
}
```

### The optional checker

```
python tools/redaction_check.py PATH [--redacted-out PATH] [--manifest-out PATH] [--max-bytes N]
python tools/redaction_check.py --list-rules
```

The checker reads one local file, applies the rules in order, prints one summary
line and one `class=<class> rule=<rule id> count=<n>` line per rule that matched,
and then runs a residual scan over its own output. `--redacted-out` writes the
redacted text, `--manifest-out` writes the single-file
`blackwall.support-bundle-manifest/1` document, and `--max-bytes N` keeps the
first `N` bytes like the per-file cap (0 keeps the whole file). Exit status is
`0` when the residual scan finds no class left, `1` if redacted text still
matches a class or a redacted key value still carries a tail after its
placeholder (a rule bug, never expected), and `2` on a usage error or an
unreadable input. The checker opens no network connection and reads no title or
package.

On the fixture the checker reports one matched rule per class and the residual
scan reads zero:

```
redaction-check: rules_version=1 source=support-bundle-fixture.log classes=5 values=10 residual=0
class=user-folder rule=user-folder-rooted-path count=1
class=user-folder rule=user-folder-env-reference count=1
class=bearer-token rule=bearer-header count=1
class=bearer-token rule=basic-header count=1
class=bearer-token rule=jwt-token count=1
class=secret-shaped rule=secret-assignment count=2
class=secret-shaped rule=secret-prefix count=1
class=email rule=email-address count=1
class=account-id rule=account-id-field count=1
```

`tests/test_redaction_check.py` (standard library `unittest`, run in the CI
`gates` job) holds the class table, rule ids, caps and opt-in default of this
section equal to the checker constants, runs the fixture through the checker,
and checks that the redacted output leaves no class behind.

### The report content-safety checker (issue #1230)

**Contract line.** A report carries names, counts and codes only and never
program bytes: no eight-byte window of supplied section data may appear in a
report, raw or as its hex spelling, except a window inside a declared
legitimate name string or a low-entropy padding window (eight identical bytes,
one of `0x00`, `0xCC`, `0xFF`, `0x90` or `0x20`).

[`tools/redaction_check.py`](../tools/redaction_check.py) carries the checker
beside the redaction rules, standard library only:

```
python tools/redaction_check.py --content-safety REPORT --section-data SECTION_PATH [--section-name NAME ...]
```

It parses the report text and flags every contiguous eight-byte window of the
supplied section data it finds, spelled either as its raw ASCII/UTF-8 bytes or
as hex. A hex spelling is matched regardless of letter case, optional `0x`
byte prefixes and any run of whitespace, comma, semicolon, colon, underscore
or dash between bytes, so a hex dump and a compact hex field both match.
`--section-name NAME` declares a legitimate name string; a window that is a
contiguous substring of a declared name is exempt. Low-entropy padding windows
are exempt without a declaration. Exit status is `0` when no window is
flagged, `1` when any window is flagged and `2` on a usage error or an
unreadable input. The checker opens no network connection and reads no title or
package.

`tests/test_redaction_check.py` (`TestContentSafety`) holds the contract with a
synthetic fixture module
[`tests/fixtures/redaction/content_safety_fixture.py`](../tests/fixtures/redaction/content_safety_fixture.py).
A seeded clean report passes; tampered copies of it carrying a copied section
string, a hex dump and a JSON field each fail; and a legitimate name string and
the low-entropy padding windows are not flagged.

### The support bundle assembler (issue #853)

[`tools/support_bundle.py`](../tools/support_bundle.py) builds the bundle
described above from a directory of run folders. It is a local tool, standard
library only, and the exact command is:

```
python tools/support_bundle.py RUNS_DIR --out BUNDLE_DIR [--include-dump]
```

`RUNS_DIR` holds one folder per run. The newest three run folders, by the
newest artifact modification time each holds, become `run-1` (newest) through
`run-3` (oldest); a `RUNS_DIR` that itself holds the artifacts counts as one
run. Each run folder (and its `dumps` subfolder) is searched for its artifacts:
`frame-log.txt`, `boot-report.json`, the `diagnose` report (`diagnose.txt`,
`diagnose.md` or `diagnose.json`), the crash evidence record
(`crash-evidence.json` or the newest `blackwall-crash-evidence-*.json`), the
crash report log (`crash-report.log` or `blackwall-crash-report.log`) and, only
with the opt-in flag, the newest minidump (`minidump.dmp`,
`blackwall-minidump-*.dmp` or the WER LocalDumps name `blackwall.exe.*.dmp`). A
missing source file is left out of the bundle and the manifest.

Every text member is redacted with the rules of `tools/redaction_check.py` and
scanned for residuals before anything is written. A residual match refuses the
whole bundle: the command exits `1`, writes no bundle and leaves the output
folder absent or empty. A source file longer than its cap is cut at the cap
with the head kept and the manifest marks it `truncated`; the written redacted
bytes are capped too. Files are added newest run first in layout order, and a
file that would push the bundle past the total cap is left out and is absent
from the manifest's file list. The opt-in `minidump.dmp` is the only binary
member: it is copied byte for byte under its own cap, is recorded with zero
`classes_redacted` counts and is excluded unless `--include-dump` is given, so
a bundle without the flag names no `.dmp` file. The manifest at the bundle root
is the `blackwall.support-bundle-manifest/1` document above with `schema`
first; it is deterministic and carries no timestamp.

The command prints one summary line:

```
support-bundle: rules_version=1 runs=3 files=15 bytes=10234 residual=0 dump=excluded out=BUNDLE_DIR
```

Exit status is `0` bundle written and residual clean, `1` a residual class
remained (bundle refused, nothing written) and `2` a usage error, an unreadable
input or a non-empty output folder. **The assembler never uploads anything.**
It opens no network connection, the bundle stays on the local disk and a
contributor attaches it by hand after reading the manifest.
`tests/test_redaction_check.py` (`TestSupportBundleAssembler`, standard library
`unittest`) covers the newest three runs, the manifest members and caps,
truncation, a residual refusal, the opt-in dump default and the bundle total
cap.

## The WER LocalDumps companion script (issue #862)

[`tools/wer_localdumps.ps1`](../tools/wer_localdumps.ps1) is the companion
script for a Windows Error Reporting dump of `blackwall.exe`. The terminating
guest fault's in-process report does not always reach disk, and the WER record
the Event Log keeps names only the exception code and address. WER LocalDumps
makes WER itself write a full user-mode dump next to that record, whatever
killed the process.

The script writes the per-app key
`HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\blackwall.exe`,
which lives under HKLM, so the enable and disable modes need an elevated
PowerShell and the script refuses to continue without one. The runner's own
self-minidump (`BLACKWALL_MINIDUMP_DIR`, default
`%LOCALAPPDATA%\Blackwall\minidumps`) stays the registry-free path that works
without elevation. `-Check` only reads the key and returns before the
elevation check, so it runs unelevated and changes nothing.

```
tools/wer_localdumps.ps1            # enable
tools/wer_localdumps.ps1 -Disable   # remove the per-app key
tools/wer_localdumps.ps1 -Check     # show the current state, change nothing
```

| Mode | Command | Effect |
| :--- | :--- | :--- |
| Enable (default) | `tools/wer_localdumps.ps1` | Creates the per-app key with the dump settings below and creates the dump folder. |
| Disable | `tools/wer_localdumps.ps1 -Disable` | Removes the per-app key. |
| Check | `tools/wer_localdumps.ps1 -Check` | Prints the current state and changes nothing. |

A dump lands in `DumpFolder` as `blackwall.exe.<pid>.dmp`. The default
`DumpFolder` is `%LOCALAPPDATA%\CrashDumps`; the `-DumpFolder DIR` parameter
names another directory and the script creates it. The script sets `DumpType`
to `2` (the full user-mode dump, with the guest image and the driver modules
the stack resolves against the PDBs) and `DumpCount` to `5`.

**Privacy.** The script never uploads anything: it writes only the registry
key and the dump folder on the local disk. A dump joins a support bundle only
as the opt-in dump of the support bundle contract above, included only when
the contributor asks for it with `--include-dump`.

**Handing a WER dump and a diagnose report to the support bundle tool.**
`python tools/support_bundle.py RUNS_DIR --out BUNDLE_DIR [--include-dump]`
searches each run folder and its `dumps` subfolder for its sources.

1. Run `blackwall diagnose <package_dir> --out RUN_DIR` for the failing run.
   The command writes `diagnose.json`, `diagnose.md` and `boot-report.json`
   into `RUN_DIR`; the assembler accepts any of `diagnose.txt`, `diagnose.md`
   or `diagnose.json` as the run's diagnose report and stores it as the
   `diagnose.txt` bundle member.
2. Copy the WER dump `blackwall.exe.<pid>.dmp` into the run folder or its
   `dumps` subfolder. The assembler accepts the WER name directly
   (`blackwall.exe.*.dmp`), so a manual rename is no longer required; when
   several dump names are present the newest match by modification time is
   taken.
3. Run `python tools/support_bundle.py RUNS_DIR --out BUNDLE_DIR --include-dump`.
   Without `--include-dump` the dump is excluded by default and the bundle names
   no `.dmp` file. The diagnose report is redacted and residual-scanned like
   every text member; the dump is copied byte for byte and is not redacted.
   The assembler never uploads the bundle.
