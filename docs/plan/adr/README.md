# Architecture decision records

A decision that binds future work goes here as an ADR: one file per
decision, numbered `0001-<slug>.md`, never rewritten after acceptance. A
new decision that reverses an old one gets a new ADR that supersedes it.

## Format

```markdown
# 0001 - <title>

Date: YYYY-MM-DD
Status: accepted | superseded by 00XX

## Context
What forced the decision.

## Decision
What was decided, in one paragraph.

## Consequences
What this makes easier, harder or impossible.
```

## Index

| ADR | Title | Status |
|---|---|---|
| 0001 | C++ as core language (Blackwall core) | accepted |
| 0002 | Reading third-party material as reference | accepted |
| 0003 | A native runner, no published build, access by invitation | accepted (distribution superseded by 0006) |
| 0004 | XMem per-range memory policy | accepted |
| 0005 | Two shadow slab allocators, both unwired | accepted |
| 0006 | Lilith Dear ImGui launcher and cross-platform releases | accepted |
