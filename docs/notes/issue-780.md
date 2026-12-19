# Doc notes for issue 780

[[entry]]
title = Frame log: redaction before sharing a log
doc = docs/FRAME_LOG.md
section = frame-log/entries
order = 780
text <<BLACKWALL_TEXT

## Redaction before sharing a log (issue #780)

A frame log names no title, yet a log a contributor pastes or attaches can
still carry a user folder path, a token or an account id from the surrounding
run. [`CRASH_EVIDENCE.md`](CRASH_EVIDENCE.md#log-redaction-rules-and-the-local-support-bundle-issue-780)
defines the redaction classes, the local support bundle layout and its caps,
and the optional offline checker
[`tools/redaction_check.py`](../tools/redaction_check.py) applies those rules to
one local file and names every rule it used, with a fixture under
`tests/fixtures/redaction/`. The session metadata comment line above is written
to need no redaction, and redaction still runs over a bundle before it leaves
the machine. Nothing uploads a log automatically.
BLACKWALL_TEXT

[[entry]]
title = Docs and tooling: log redaction rules and a bounded local support bundle
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 780
text <<BLACKWALL_TEXT
- [x] **Docs and tooling: log redaction rules and a bounded local support bundle ([Issue #780](https://github.com/Blackwall-xs/blackwall-core/issues/780), `n/docs-and-tooling-define-log`):** the crash evidence record and the minidump existed without a written contract for handing a support bundle to a maintainer, so a contributor had no rule list for what a bundle must remove. **The contract** in `docs/CRASH_EVIDENCE.md` section "Log redaction rules and the local support bundle" names five redaction classes (`user-folder`, `secret-shaped`, `bearer-token`, `email`, `account-id`), each rule id and its whole-value placeholder `<redacted:<class>>`, the hide-more rule for ambiguous values, what a bundle never carries, the local bundle layout with per-file caps (`manifest.json` 16384, `frame-log.txt` 2097152, `boot-report.json` 262144, `diagnose.txt` 262144, `crash-evidence.json` 65536, `crash-report.log` 262144), the newest 3 runs, the 4194304-byte bundle cap, the opt-in 64 MiB dump excluded by default, the explicit no-upload rule and the `blackwall.support-bundle-manifest/1` manifest schema. **The optional checker** `tools/redaction_check.py` (standard library, offline) applies the rules in order, prints `class=<class> rule=<rule id> count=<n>` per matched rule, writes redacted text and a single-file manifest, applies `--max-bytes` truncation and runs a residual scan over its own output (exit 0 clean, 1 residual, 2 usage). `docs/FRAME_LOG.md` links the contract and `docs/SCHEMAS.md` lists the manifest tag. **Fixtures and tests:** `tests/fixtures/redaction/support-bundle-fixture.log` (synthetic values only) redacts every class with residual 0; `tests/test_redaction_check.py` (standard library `unittest`, 23 tests, run in the CI `gates` job) covers every rule, benign lines unchanged, idempotence, the manifest schema and determinism, truncation, the CLI exit codes, and a drift check that holds the doc class table, rule ids, caps and opt-in default equal to the checker constants. Class A (documentation plus an offline checker), no runner switch and no CTest target: Phase E stays 100% (10.0% weighted) and Total AAA Title Readiness stays 100.0%. *Honest gaps:* no bundler exists in this tree yet, so the layout and caps are a documented contract exercised through the checker's single-file manifest and `--max-bytes`; a line a rule cannot classify is left for the reviewer; and no retail title was run. *(Phase E stays at 100%; no new CTest target)*
BLACKWALL_TEXT

[[entry]]
title = Issue 780 log redaction rules and the bounded local support bundle
doc = docs/HANDOFF.md
section = handoff/milestones
order = 780
text <<BLACKWALL_TEXT
* **Issue #780 (`n/docs-and-tooling-define-log`):** the log redaction rules and the bounded local support bundle contract live in `docs/CRASH_EVIDENCE.md` section "Log redaction rules and the local support bundle": five redaction classes (`user-folder`, `secret-shaped`, `bearer-token`, `email`, `account-id`) with rule ids and whole-value placeholders, the hide-more rule, what a bundle never carries, the bundle layout with per-file caps (manifest 16384, frame log 2097152, boot report 262144, diagnose 262144, crash evidence 65536, crash report log 262144), the newest 3 runs, the 4194304-byte bundle cap, the opt-in 64 MiB dump excluded by default and the explicit no-upload rule. The optional offline checker `tools/redaction_check.py` applies the rules, names each matched rule, writes redacted text and a `blackwall.support-bundle-manifest/1` manifest and runs a residual scan over its own output. `tests/fixtures/redaction/support-bundle-fixture.log` and `tests/test_redaction_check.py` (23 tests, CI `gates` job) cover every rule and the doc-to-tool drift. Class A: no runner switch, no CTest target, Phase E stays 100% and Total AAA Title Readiness stays 100.0%. No bundler exists in this tree yet.
BLACKWALL_TEXT
