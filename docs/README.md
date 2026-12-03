# Blackwall Documentation

Central index for Blackwall's technical documentation (`Blackwall-6/Blackwall`, GPL-3.0-or-later).

| Document | Audience | Contents |
|---|---|---|
| [README.md](../README.md) | Everyone | Project overview, live subsystem status, build/test quickstart, running synthetic & real titles |
| [ARCHITECTURE.md](ARCHITECTURE.md) | Core & shim developers | Module layout, PE64/IAT loading, `QueryApiImpl` COM proxies, `MEM_GRAPHICS` aliasing, D3D12.X, DXR, `GDeflate`, `XMA2` |
| [ROADMAP.md](ROADMAP.md) | Contributors & maintainers | Tier 1, Tier 2, and Tier 3 implementation milestones and verification status |
| [HANDOFF.md](HANDOFF.md) | Maintainers & AI agents | Living session log, exact `vcvars64.bat` + Ninja build commands, commit history, and active queue |
| [status.html](status.html) | Everyone | Interactive subsystem coverage & export dashboard (`tools/generate_status.py`) |

Planning, ADRs, RE studies, and CI gates live in `Blackwall-6/Blackwall-private`.
