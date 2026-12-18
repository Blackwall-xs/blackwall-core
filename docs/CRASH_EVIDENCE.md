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
| 11 | `clean-exit` | high | `boot_exit_class` is `clean` with no record, fault class, code, device loss or memory class. |
| 12 | `other-fault` | low | Any other crash evidence: a record, a fault code, a fault class or a non-clean exit class. |

When no row matches, the answer is class `none` with `matched` false and
confidence low. That is a run that carries no crash evidence at all.

A result carries the class, the confidence and one evidence line naming what
matched, for example `device-lost code 0x887a0005` or `boot class stall`.

## The diagnose report

`blackwall diagnose` builds the input from its own run: the parsed crash
evidence record, the bounded boot's exit class, the terminating fault, the
commit lines the run logged and the device-lost state, then calls
`ClassifyCrashEvidence`. The answer is additive in `blackwall.diagnose/1`:

```json
"crash_classification": {
  "class": "access-violation",
  "confidence": "high",
  "evidence": "code 0xc0000005"
}
```

The Markdown prints the same value on the line after the verdict:

```
**Crash class.** `access-violation` (confidence high): code 0xc0000005
```

The member and the Markdown line are emitted only when a rule matched. A run
that ended clean with no crash evidence matches `clean-exit` in the pure
function, and the report keeps that run's JSON and Markdown byte-identical to
the pre-#758 output by emitting nothing. A malformed record folds nothing, so
the same rule applies and the command still exits 0.

## What the table does not do

- It does not read a log for a title name, a store, a package or a guest
  address, and it does not keep a per-title rule.
- It does not change the verdict sentence, the ranked findings or the
  `crash_evidence` object.
- It is a deterministic table over recorded fields, not a diagnosis: it names
  the evidence class a launcher can show and a person can check.
