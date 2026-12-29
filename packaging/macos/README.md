<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# mcplive on macOS — packaging notes

Status: **recipe only, NOT proven.** No macOS build of this fork has been
produced or tested yet. Derived from upstream Kdenlive's macOS setup plus
a source audit of the MCP code paths.

## How upstream packages

Upstream builds a `Kdenlive.app` bundle via CMake (`MACOSX_BUNDLE` in
`src/CMakeLists.txt`, `data/Info.plist`, bundle id `org.kde.Kdenlive`)
with dependencies from KDE Craft (macOS target) or Homebrew/MacPorts for
development builds, then ships a `.dmg` (Craft's dmg packager /
`macdeployqt`-style bundling of Qt + KF6 + MLT + FFmpeg), code-signed and
notarized for distribution. `kdenlive.entitlements` at the repo root
currently only requests microphone access
(`com.apple.security.device.audio-input`).

## What changes for the fork

- **Bundle/binary**: unchanged (`Kdenlive.app`, `kdenlive` binary inside
  `Contents/MacOS/`). MCP is compiled in by default (`BUILD_MCP=ON`),
  adding only a `Qt::Network` link — already in the bundle via Qt.
- **MCP client launch path**: clients spawn the binary directly, e.g.
  `/Applications/Kdenlive.app/Contents/MacOS/kdenlive --mcp` (stdio) or
  `--mcp-bridge` for the live GUI. Document this exact path in client
  configs (`dev-docs/mcp/clients.md`); `open -a` does not pass stdio.
- **GUI live transport**: `QLocalServer` on macOS is a Unix domain socket
  under the temp/runtime dir, same as Linux — `UserAccessOption`
  restricts it to the current user. Should behave like the tested Linux
  path; still unproven on macOS.
- **Discovery file**: `mcplive-mcp.json` under `XDG_RUNTIME_DIR` (unset on
  macOS) → `QStandardPaths::RuntimeLocation` (typically
  `~/Library/Caches`-adjacent or empty) → `TempLocation` (`$TMPDIR`,
  per-user on macOS). 0600 permissions work as on Linux.
- **Sandbox/entitlements**: if the app is ever sandboxed (Mac App Store
  style), the local socket + discovery file + spawning
  `kdenlive_render`/ffmpeg/ffprobe subprocesses and reading user media
  outside the container all need entitlements
  (`com.apple.security.network.server`/`client` for loopback HTTP mode,
  app-groups or temporary-exception for the shared socket dir, etc.).
  The current non-sandboxed dmg distribution needs none of this; keep it
  that way unless distribution channel changes. Hardened-runtime
  notarization may still flag subprocess/JIT-ish behaviour — test the
  notarized build, not just the local one.
- **stdout reservation**: `reserveStdoutForMcp()` uses dup/dup2 on
  non-Windows, so macOS gets the same protection as Linux.

## Recipe (unproven)

1. Build deps via KDE Craft macOS target (upstream route) or a
   Homebrew-based dev prefix; configure this repo with default options
   (do not pass `-DBUILD_MCP=OFF`), `CMAKE_OSX_ARCHITECTURES` as needed
   (arm64 / x86_64 / universal — MLT/FFmpeg availability decides).
2. `cmake --build` + install into a staging prefix; bundle with Craft's
   packager or `macdeployqt` + manual copying of MLT/KF6 data.
3. `hdiutil create` the `.dmg`; sign + notarize for distribution.
4. Smoke test: `Contents/MacOS/kdenlive --mcp` with a client, GUI opt-in
   + `--mcp-bridge`, render job, on the notarized artifact.

`build-dmg.sh` in this directory sketches steps 2–3; it has never run.
