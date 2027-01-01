<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# mcplive on Windows — packaging notes

Status: **recipe only, NOT proven.** No Windows build of this fork has been
produced or tested by the mcplive project yet. Everything below is derived
from how upstream MCPLive packages for Windows plus a source audit of the
MCP code paths; treat the first real build as a bring-up task.

## How upstream packages

Upstream MCPLive ships Windows builds produced by KDE Craft
(`.craft.ini` in the repo root; the MSVC blueprint enables
`kde/kdemultimedia/kdenlive.packageAppx=True`, i.e. an MSIX/AppX package,
and Craft also produces the classic NSIS installer). There is also
`packaging/kdenlive-msys2.sh`, a legacy MSYS2/MinGW build script.
The fork does not need a new packaging system: it needs the same Craft
blueprint pointed at this repo, with MCP left enabled.

## What changes for the fork

- **Binary name**: `mcplive.exe` (target renamed in `src/CMakeLists.txt`; renderer stays
  `kdenlive_render.exe`). MCP is compiled in by default
  (`BUILD_MCP=ON` in the top-level `CMakeLists.txt`) and adds only a
  `Qt::Network` link dependency — no new DLLs to bundle beyond QtNetwork,
  which Craft's Qt already ships.
- **No extra runtime files**: the MCP server is embedded; presets/prompts
  are compiled in or read from existing data dirs. `kdenlive_render.exe`
  (already shipped upstream) is what the `render` tool spawns.
- **GUI live mode transport**: `QLocalServer` on Windows is a **named pipe**
  (`\\.\pipe\mcplive-mcp-<pid>`), not a filesystem socket. Verified in
  source: `src/mcp/transport/localsockettransport.cpp` uses plain
  `QLocalServer` with `UserAccessOption` (on Windows Qt turns that into a
  pipe ACL restricted to the current user) and `removeServer()` before
  listen (a no-op-ish cleanup for pipes). No code change should be needed,
  but this has never run on Windows — first bring-up must test
  GUI + `--mcp-bridge` end to end.
- **Discovery file**: `src/mcp/discovery.cpp` writes `mcplive-mcp.json`
  under `XDG_RUNTIME_DIR` → `QStandardPaths::RuntimeLocation` →
  `TempLocation`. On Windows RuntimeLocation is typically empty, so it
  lands in `%TEMP%`. The 0600 permission step is Unix-flavoured
  (`QFile::setPermissions`); on NTFS that maps poorly — the token file's
  real protection on Windows is the per-user `%TEMP%` ACL. Audit item.
- **stdout reservation**: `reserveStdoutForMcp()` returns -1 on
  `Q_OS_WIN` (no dup2 trick), so library `printf` noise could in principle
  pollute the stdio JSON-RPC stream on Windows. Known gap; the stdio
  transport still works if nothing else writes to fd 1. Also verify the
  executable is built as a console-subsystem binary (or that `--mcp`
  attaches to the parent console) — a GUI-subsystem `mcplive.exe` has no
  inherited stdio when launched from a terminal, which would break every
  MCP client's stdio launch. **This is the #1 bring-up check.**
- **CRLF**: JSON-RPC framing is newline-delimited; ensure stdin/stdout are
  not translated (binary mode) or `\r\n` may appear in frames. Qt/QFile
  paths are fine; raw fd writes need checking on Windows.

## Recipe (Craft, unproven)

1. Install KDE Craft per upstream docs; select the
   `windows-msvc2026_64-cl` (or MinGW) target matching `.craft.ini`.
2. Point the `kde/kdemultimedia/kdenlive` blueprint's source at this fork
   (local checkout override), keep default CMake options — do **not** pass
   `-DBUILD_MCP=OFF`.
3. `craft kdenlive` then the packaging step (`--package` / NSIS or AppX
   per blueprint settings).
4. Smoke test on a clean VM: `mcplive.exe --mcp` with an MCP client
   (initialize + tools/list), GUI opt-in + `--mcp-bridge`, render job.

`build-craft.ps1` in this directory sketches steps 2–3; it has never run.
