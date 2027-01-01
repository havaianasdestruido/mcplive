<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCPLive × ArtCraft suite

MCPLive integrates with the ArtCraft suite (storytold) as a **community app**:
it installs from its own repo and is labelled community in the launcher.
Acceptance into ArtCraft's signed hosted catalog is upstream's decision;
`packaging/artcraft/mcplive.craft-app.json` is the complete submission
payload, mirroring `CraftApp` in craft-launcher's `catalog.rs`
(id/name/tagline/colours/repo/bundle `ultimate.quack.mcplive`).

## Pieces (tools/artcraft/)

| Tool | What |
|---|---|
| `validate_manifest.py` | Checks the manifest against launcher catalog rules |
| `detect.py` | Finds an install ($MCPLIVE_BIN, PATH, desktop entry) and probes MCP `initialize` |
| `mcp_config.py` | Generates assistant config with **both** servers: `ArtCraft` (craft-ai-mcp gateway, `--stdio`) and `MCPLive` (`--mcp` headless or `--mcp-bridge` live GUI), in json (Claude Code/Desktop), cursor, vscode, vscode-portable (VS Code Copilot `.mcp.json`) and codex formats (codex emits `startup_timeout_sec = 120` for MCPLive); `--merge` preserves other servers |
| `acceptance.py` | End-to-end: catalog → detection → config → probe. Mocks by default; `--mcplive <path>` probes the real binary |

## Assistant setup

```sh
python3 tools/artcraft/mcp_config.py --root ~/videos --merge ~/.config/claude/mcp.json
python3 tools/artcraft/mcp_config.py --format codex --bridge   # live GUI, Codex TOML
```

The assistant then sees the whole suite through the ArtCraft gateway and
video editing through MCPLive, side by side, with file access scoped by
`MCPLIVE_MCP_ROOTS`.

## Strict acceptance (A12)

`tools/artcraft/a12_strict.py` re-validates the manifest and the generated
config (json/vscode/codex re-parsed, merge preserves foreign servers),
detects the install fail-closed (explicit binary, PATH, desktop Exec) and
probes each server with its own argv (`--mcp`/`--mcp-bridge` for MCPLive,
`--stdio` for the gateway) against mocks that reject wrong argv. The
fenced commands in this page are themselves checked, not just prose:

```sh
python3 tools/artcraft/a12_strict.py acceptance
python3 tools/artcraft/a12_strict.py check-doc dev-docs/mcp/artcraft.md
```

MCPLive ships one binary for GUI and MCP (`mcplive --mcp` / `--mcp-bridge`); there is no `mcplive-cli`, and the manifest's `cli.name` says so. The gateway is probed with `craft-ai-mcp --stdio`, MCPLive with `--mcp`.
