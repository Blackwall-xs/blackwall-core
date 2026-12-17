# 0003 - A native runner, no published build, access by invitation

Date: 2026-12-05
Status: accepted

## Context

Three facts about Blackwall were true but written down in different places and
in different words, so documents contradicted each other:

- The project was described in some places as an emulator and in others as a
  title runner. The core README says "it is not an emulator", the core
  `CONTRIBUTING.md` called the tree "the emulator core", and the glossary
  defines HLE as "high-level emulation".
- Whether a build is available was never stated in the repository documents,
  and there is none: no release, no installer and no download.
- Both code repositories are private, and the only route in was described on
  the public site, not in the repositories themselves.

The owner settled all three points on 2026-12-05, and they bind every future
document, issue, pull request and commit message of the org.

## Decision

**Positioning.** Blackwall is a native x64 title runner. It maps a title's own
x64 code into a host process and replaces the console libraries Windows does
not have; it emulates no console CPU and no console hardware. Handling a small
set of individual Zen 2 / SSE4a instructions the host CPU lacks, through a
vectored exception handler, is not CPU emulation and does not make the project
an emulator. HLE stays a term for reimplementing a console library's API on
top of host services (see [`GLOSSARY.md`](../GLOSSARY.md)); it describes a
technique used by the runner, not the kind of program Blackwall is. No org
document describes Blackwall as an emulator.

**Distribution.** No build is published: there is no release, no installer, no
download and no download link, because nothing runs end to end yet. A future
published build needs a new ADR that says what it is, who may run it and what
it does not do. Until then, the only thing that runs is what a contributor
builds from their own checkout.

**Access.** Both code repositories are private and entered by invitation. The
way in is the Blackwall Discord (<https://discord.gg/eeuYhcP3av>): join it, say
what you want to work on, and a maintainer sends the invitation. There is no
anonymous contribution path and no public issue tracker for code. The site is
the public surface; the plan and the core stay private.

## Consequences

- README, `PLAN.md`, `CONTRIBUTING.md`, `AGENT.md` and the site's documents
  use the same three statements, so a reader cannot get a different answer
  from a different file.
- A contributor or tester who is not invited is told the route in, instead of
  finding a closed repository with no explanation.
- Any future release, public mirror or open sign-up reverses a recorded
  decision and therefore needs a new ADR that supersedes this one.
- Wording about "emulation" in code comments, module names (for example
  `src/runtime/emulator.cpp`) and historical notes is not renamed by this
  decision; only what the documents say about the project is.

## Amendment (2026-12-17)

**Decision updated.** `Blackwall-xs/blackwall-core` is now a public repository (see [`CONTRIBUTING.md`](../../../CONTRIBUTING.md) section 0): anyone can read the
tree, open an issue and send a pull request; there is no invitation and no
private gate. The Access decision therefore changes from "both code
repositories are private and entered by invitation" to "the repository is
public and entered through GitHub issues and pull requests, with the Blackwall
Discord for coordination only". This reverses a recorded decision and is made
under ADR 0003's own consequence clause, which requires a new ADR for any
future release, public mirror or open sign-up; this amendment restates access
while leaving Distribution (no published build) and Positioning (native title
runner, not an emulator) unchanged.
