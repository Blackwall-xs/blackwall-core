# Security Policy

Blackwall is a local Windows application: a native x64 title runner that
loads untrusted guest binaries into the caller's own process. It is not an
emulator: no console CPU and no console hardware is emulated. A defect here can
mean a crash, unsupported-memory access, or a path that lets a guest binary do
something on the host it should not. Reports about that class of problem are
welcome.

## Reporting a vulnerability

**Do not open a public issue.** This repository is private and entered by
invitation, but an issue is still the wrong place: it is visible to everyone who
has been invited and it tells nobody who can fix the problem first.

Report privately, in one of these two ways:

1. **GitHub private vulnerability reporting**, if it is enabled for this
   repository: open the repository's **Security** tab and choose
   **Report a vulnerability**. If that button is not there, the feature is not
   enabled and you should use the second route instead.
2. **The maintainers, through the project Discord server** (`@7lokii`,
   `@xydrogen-z`, `@MarcosJava24`). Send the report directly to one of them
   rather than posting it in a public channel.

Please do not open a pull request that demonstrates the problem in public
either; send the description first and we will tell you how to land a fix.

## Scope

In scope: the code in this repository — the loader and in-process mapper, the
HLE shims, the D3D12.X and shader translation paths, the CLI runner, and the CI
and hook scripts.

**This project must never contain game data, title offsets, keys or captures.**
That is a hard rule of the project, not a preference. A report that includes any
of it — title names, build names, offsets, asset names, dumps, captures,
decryption keys, or a copied proprietary binary — **will be closed**, and the
material will be deleted rather than kept. Describe a problem with synthetic
input from `tests/synthetic_games/` or with a description of the mechanism; if
you believe a real-title detail is genuinely required, say so and wait for a
maintainer to agree before sending it.

## What a useful report contains

- **The build you were on:** the commit SHA of the tree you built, and the
  configuration (Release/Debug, compiler version, `--gpu` or `--warp`).
- **`blackwall diag` output**, where the problem involves the graphics device or
  the adapter — it prints the adapter, whether it is WARP, whether `ID3D12Device5`
  is available, and the ray-tracing tier.
- **Steps to reproduce:** the command line, and a synthetic package or test that
  reproduces it if you have one.
- **What you expected against what happened:** the actual error, exit code, or
  crash code (for example `0xC0000409`) and where it was raised.
- **Anything you already ruled out,** so the same ground is not covered twice.

## What happens to a report

Reports are handled by the maintainers of this repository: we will try to
reproduce the issue, decide whether it is a security problem or an ordinary bug,
and fix it through a pull request that mentions the report. Handling times are
not promised — this is a small volunteer project and no response window is
committed to — but a private report will not be dropped silently, and you will
be told when it has been triaged.

## Supported versions

There are no released versions and no release branches. Fixes land on `main`, so
a report should be against a recent commit of `main`; older commits and older
local builds are not maintained.
