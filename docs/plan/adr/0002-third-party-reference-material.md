# 0002 - Reading third-party material as reference

Date: 2026-12-05
Status: accepted

## Context

Issue #40 asks whether the jaxe-amd compatibility build holds techniques that would make Blackwall more stable or faster. Reading another project's binaries or sources can break the clean-room rule in PLAN.md: Blackwall is built clean-room, and org content must not describe this project as following, mirroring or adapting an external project's method. Before the jaxe-amd archive was read, no policy existed for what may be read, what may not be copied, how to cite a reference, or who may do the reading. Issue #43 tracks this decision.

## Decision

Only what a person who already holds the material may read, on their own machine, may enter this repository as a finding:

- **May be read and recorded:** structure, folder layout, build system, language, public API names, PE metadata, file hashes, import and export surfaces, and observed behaviour (what the build does, not how it is written inside). Records carry hashes and API names only, never code.
- **May not be copied or recorded as a requirement:** source code, decompiled code, game data, assets, strings from the third-party build, thread names, source file paths, CLI verbs and flags, internal comment text, personal paths, and any value that came out of a title. The reference build is a data point, not a specification for us.
- **Citation:** a reference may be cited as evidence for or against our own decisions. Org content (issues, pull requests, commit messages, docs) must not say that the Blackwall method follows, mirrors or adapts another project's method.
- **Who may read:** only someone who already holds the material. Nothing is downloaded into a repository, and the archive itself is never committed or mirrored; its hash is shared instead.
- **Licence carve-outs, recorded at read time:** a GPL-3.0 binary whose source offer cannot be met may be read, but not relied upon for source; the FidelityFX binaries inside the jaxe-amd archive forbid reverse engineering, so they are metadata-only (hash, PE version resource, documented public entry points); the Microsoft Agility SDK runtime is redistributable, its version is a fact we may record, and we derive nothing from it.

## Consequences

- Findings about third-party builds live in `docs/plan/re/` with an evidence level (A/B/C), stating what was measured versus inferred.
- ADRs and task files argue from our own design, public documentation and our own runs; the reference build appears as a data point only.
- No org content may describe Blackwall's method as mirroring an external project.

## Addendum 2026-12-05 - one project's permission is not another's

This policy is the only way third-party material enters our thinking when no
permission exists. It does not become a permission because a different project
was authorised: this repository's licence recorded in ADR 0001 covers this
repository's core and nothing else. In particular, the Rust translator referred
to in earlier working notes as `mandy-main` is read under this ADR only - its
source, file paths, internal names, comments and structure are not copied,
vendored or recorded as requirements, and no org document describes our
implementation as following it. Notes that named its internal files were
removed for that reason.

## Addendum 2026-12-14 - where the findings themselves live

The policy above is kept as accepted. What it did not settle is where a finding
about a third-party build sits, and the answer decided at the migration is:
not in this tree. The findings and the repository catalogue written under this
ADR stay in the archived planning repository and its history, because the rule
in `CONTRIBUTING.md` section 4 keeps reference material named outside the
repository. Everything this ADR taught is carried here in our own words, in
`docs/plan/re/`, in the task records and in the code.
