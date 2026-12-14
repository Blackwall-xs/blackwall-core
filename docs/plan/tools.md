# Development tools

> **Provenance.** Written in the planning repository and carried over with the
> rest of the record under issue
> [#357](https://github.com/Blackwall-xs/blackwall-core/issues/357). Two steps
> below named tools that were retired with that repository; they now point at
> this tree. See [README.md](README.md).

List of tools, MCP servers, and skills useful for contributing to Blackwall. Each contributor installs and configures what they need locally; nothing from this list is committed to the repository.

## Downloads

| Tool | Where to get it | SHA-256 of the pinned asset | Can it be shared? |
|---|---|---|---|
| Ghidra | https://github.com/NationalSecurityAgency/ghidra/releases (Apache-2.0, current release: Ghidra 12.2) | `2c2cd776db3c1f6a097ba418922378ac3649cadd5e844a6f5f088ae628a7be67` (asset `ghidra_12.2_PUBLIC_20261016.zip`) | Yes, public download |
| Ghidra MCP bridge (`bridge-mcp-ghidra`) | https://github.com/bethington/ghidra-mcp/releases — asset `ghidra_mcp_bridge-<version>-py3-none-any.whl` (current release: 7.1.0) | `cbeee8e039838f6d85f2e9193923765d6b7bfeb71db8a35d176377119842486b` (asset `ghidra_mcp_bridge-7.1.0-py3-none-any.whl`) | Yes, public download |
| GhydraMCP (`ghydra` CLI) | https://github.com/starsong-consulting/GhydraMCP/releases/tag/v3.0.0-rc.1 (Apache-2.0, current release: 3.0.0-rc.1) | `02cb82209e20e2fa19528f15fface3ca9cf5663e1c6931f38cba595d4b081875` (asset `Ghydra-v3.0.0-rc.1-20260618-063536-ghidra12.1.2.zip`) | Yes, public download |
| Security-Labs MCP servers | Kept in a private repository; no public download | n/a | **No.** Private. Ask a maintainer if a task needs one. |
| Skills | Kept locally; not published anywhere | n/a | **No.** Not shared yet. See [Available skills](#available-skills). |

Install the Ghidra MCP bridge from the downloaded wheel:

```
uv tool install ./ghidra_mcp_bridge-<version>-py3-none-any.whl
```

or, without `uv`:

```
pip install ./ghidra_mcp_bridge-<version>-py3-none-any.whl
```

Both commands install the `bridge-mcp-ghidra` console script, which on Windows is `bridge-mcp-ghidra.exe`. It lands in the tool's own bin directory; put that directory on `PATH` or use the absolute path in `mcp.json`.

### What is not shared

Security-Labs holds the source of most MCP servers below. It lives in a private repository and is not published, so it cannot be downloaded. The skills listed in this document are maintained locally and are not published either.

Not having them does not block the plan: documents, C++ code, tests and reviews can all be done without a private MCP server or a private skill. Ask a maintainer when a task genuinely needs one.

## MCP servers

Configured in the agent's `mcp.json`. Each points to a local executable or script. The `ghidra` server comes from the public bridge above; the other five come from Security-Labs and are private.

| MCP | What it does | Local command |
|---|---|---|
| `ghidra` | Read-only reverse engineering on imported programs. Bridge at `http://127.0.0.1:8089`; requires Ghidra CodeBrowser open. | `bridge-mcp-ghidra.exe` |
| `debugger-mcp` | Process and memory debugging. | `debugger.py` in the Security-Labs venv |
| `scanner-mcp` | System/network scanning. | `scanner.py` in the Security-Labs venv |
| `engagement-mcp` | Security engagement management. | `engagement_mcp.py` in the Security-Labs venv |
| `recon-mcp` | Reconnaissance. | `recon.py` in the Security-Labs venv |
| `browser-security-mcp` | Browser security. | `browser_security.py` in the Security-Labs venv |

Security-Labs venvs are located in a local `mcp/.venv/` directory (and `-vmware` variants when applicable). Adjust paths in your `mcp.json` as needed.

## Ghidra

- Ghidra: download from https://github.com/NationalSecurityAgency/ghidra/releases and unpack it anywhere on your machine. No installer and no license key.
- Bridge: download the wheel from https://github.com/bethington/ghidra-mcp/releases and install it with `uv tool install` or `pip install` as shown in [Downloads](#downloads). This produces `bridge-mcp-ghidra.exe`.
- Bridge URL: `http://127.0.0.1:8089`
- Prerequisite: Ghidra CodeBrowser open with the imported program loaded.
- Use for: static binary analysis, import RE, identifying target functions for hooks.

## GhydraMCP (ghydra CLI)

- GhydraMCP: an MCP server that exposes Ghidra's reverse-engineering capabilities - program import, function listing, decompilation, cross-references - over the Model Context Protocol, so agents can query an imported program without opening the GUI.
- ghydra: the CLI companion to GhydraMCP. Script repeatable RE tasks against Blackwall core binaries: list exported functions, find call sites, and dump decompiled C for functions of interest. Decompiled output of any title binary stays outside the repository and outside issues and pull requests - it is never committed, pasted or attached.
- Install: pinned release `v3.0.0-rc.1` (2026-06-18) from https://github.com/starsong-consulting/GhydraMCP/releases/tag/v3.0.0-rc.1 (Apache-2.0). Verify the asset before unpacking it:

  ```
  certutil -hashfile Ghydra-v3.0.0-rc.1-20260618-063536-ghidra12.1.2.zip SHA256
  ```

  The expected SHA-256 is `02cb82209e20e2fa19528f15fface3ca9cf5663e1c6931f38cba595d4b081875`. That is the `ghidra12.1.2` plugin build; the same release also ships `ghidra11.4.3` and "Complete" packages, each with its own hash on the release page. Unpack the plugin zip anywhere on your machine and install it in Ghidra with `File` -> `Install Extensions`, then restart Ghidra. Upstream ships one plugin build per Ghidra version, so pick the asset for the Ghidra you run - a plugin built for another version does not load.
- Install the CLI: `pip install "ghydramcp @ git+https://github.com/starsong-consulting/GhydraMCP.git@v3.0.0-rc.1"` installs the `ghydra` executable into the Python environment's script directory. Put that directory on `PATH` or reference the absolute path in `mcp.json`. No installer and no license key.
- Prerequisite: Ghidra CodeBrowser open with the target program loaded, and GhydraMCP listening on its configured port.
- Use with Blackwall core RE work: load a core build (runner binary or a PE under study) in Ghidra CodeBrowser, connect GhydraMCP, then use `ghydra` or the `ghidra` MCP server to identify target functions for hooks, map import routing (stage N2), and inspect translation-layer candidates (stage N3). No game data, offsets from a private build, or captures may be committed - see [Repository rules](#repository-rules).

## Available skills

Skills that can be loaded by agents for specific tasks. They are not published yet, so there is no link to give: each contributor uses their own local skills directory until they are shared.

| Skill | What it's for | Where to get |
|---|---|---|
| `cpp-engineering` | C++ code engineering, review, and implementation. | Not shared yet |
| `kernel-development` | Kernel and driver development. | Not shared yet |
| `kernel-debugging` | Kernel debugging. | Not shared yet |
| `native-debugging` | Native debugging (Win32, x64). | Not shared yet |
| `security-review` | Code security review. | Not shared yet |
| `threat-modeling` | Threat modeling. | Not shared yet |
| `release-checklist` | Release checklist. | Not shared yet |

More skills may exist in your local skills directory. A contributor who does not have these skills can still do the work: they are aids for an agent, not a requirement for a pull request.

## Contributor setup

1. Install Ghidra from its official releases page and unpack it.
2. Install the Ghidra MCP bridge from the released wheel, and note the path of `bridge-mcp-ghidra.exe`.
3. For the Ghidra MCP: open Ghidra CodeBrowser, enable the bridge on port 8089, and load the program to analyze. Point the `ghidra` entry in `mcp.json` at the bridge executable.
4. Install GhydraMCP v3.0.0-rc.1 per [Downloads](#downloads): install the plugin zip in Ghidra CodeBrowser via `File` -> `Install Extensions`, restart Ghidra, then install the `ghydra` CLI from git and add its script directory to `PATH`. Point any `ghydra`-based MCP entry in `mcp.json` at the absolute path of the `ghydra` executable.
5. The Security-Labs MCP servers are private: skip them unless a maintainer gives you access.
6. Load the skills your agent needs before starting a task that requires them, or use your own equivalents while they are not shared.
7. Work in this repository starts from a claimed issue, not from a branch: see [`CONTRIBUTING.md`](../../CONTRIBUTING.md) section 1 and [`AGENT.md`](../../AGENT.md) section 3. The retired claim script of the planning repository is replaced by `gh issue edit`.

## Repository rules

- No game data (assets, executables, offsets, captures, logs) in commits.
- No personal paths in commits, PRs, or issues.
- No mention of external projects or claims that the Blackwall method mirrors any other project. The method is described in our own words.
