---
id: E1
title: Imports of the title executable
track: study
stage: 1
status: done
issue: 10
blocked_by: []
requires_gates: []
feeds_gates: []
repo: blackwall-plan-tasks
files: [docs/plan/re/imports-game-exe.md]
profile: [RE]
adrs: []
---

# E1 - Imports of the title executable

## What to build

A reverse engineering report on the imports of the title executable (Xbox Series build), recording how the import table is taken, the rule used to separate native Windows functions from console library functions, and the evidence level of every conclusion. The report goes in `docs/plan/re/imports-game-exe.md`. It records the method and the conclusions the runner needs. The table itself, its size and the console library list are game data under `AGENTS.md` section 4, so they do not enter the report or this file (decision taken in review of PR #2).

## Scope

**In scope:**
- Document the extraction method: the exact command, the tool and its version
- Document the classification rule: native Windows vs console library
- State the API families the runner has to cover, from the classification
- Evidence level for each conclusion

**Out of scope:**
- Implement any of the console libraries (that is a core task, stage 3)
- Reproduce the import table, its size, the console library list or any other
  table taken from the binary: game data under `AGENTS.md` section 4
- Download or distribute game files

## Acceptance criteria

- [x] Report in `docs/plan/re/imports-game-exe.md` with the extraction method
- [x] Classification rule (Windows vs console) documented
- [x] The API families the runner has to cover listed, with no name taken from the binary
- [x] Evidence level (A/B/C) assigned to each conclusion
- [x] The report reproduces no table, size, address or string from the binary
- [x] The report cites the command used to extract the import table (e.g. `dumpbin /imports`)

## Outcome

Completed in `docs/plan/re/imports-game-exe.md`:
- Documented the static + delay-load PE32+ import extraction workflow using `dumpbin /imports` and `dumpbin /dependents` (`Microsoft (R) COFF/PE Dumper Version 14.51.36248.0`, Evidence Level A).
- Established the 4-bucket deterministic import-routing classification rule (title-shipped side-by-side, native Windows with targeted HLE overrides, console-only shims, and logged diagnostic stubs).
- Catalogued the 9 high-level API families the runner must cover with assigned A/B/C evidence levels and zero binary/game data.
- Next step: unblock and execute Stage 1 follow-up studies `E2`–`E6` (`#11`–`#15`).
