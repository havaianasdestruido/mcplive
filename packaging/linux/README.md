<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Packaging mcplive on Linux (AppImage + Flatpak)

Fork-local recipes so the MCP server ships in a runnable artifact.
**AppImage recipe proven end-to-end 31/12/2026** (aceites): built
`mcplive-dev-x86_64.AppImage` (142662136 bytes) from a staged install in
the Arch container; staged `bin/mcplive --mcp` answered `initialize`.
Extracted AppImage content answered MCP `initialize` (Arch loader/libs
shim + melt on PATH + offscreen plugin added to the extract only;
clean-host run still pending — Ubuntu 24.04 host glibc too old for
Arch-built libs, container runtime was down). Note: without `melt`
on PATH the app hung at startup in that test; bundling melt/ffmpeg
remains an open decision (script warns). Flatpak
recipe still unbuilt (manifest validated statically only).

## What upstream already does (basis for these recipes)

| Channel | Upstream mechanism | Where |
|---|---|---|
| AppImage | KDE Craft blueprints, CI template `appimage-qt6` | `dev-docs/packaging.md`, `.gitlab-ci.yml` |
| Flatpak nightly | `.flatpak-manifest.json` at repo root, KDE `kdeapps` repo | `packaging/flatpak/README.md` |
| Flatpak stable | Flathub manifest (external repo) | github.com/flathub/ultimate.quack.mcplive |
| Snap | KDE snapcraft repo (CI job currently disabled) | `packaging/snap/`, `.gitlab-ci.yml` |

The MCP server needs no separate payload: it is compiled into
`kdenliveLib` behind `BUILD_MCP` (default **ON**, root `CMakeLists.txt`).
Packaging only has to guarantee the runtime pieces the tools spawn:

1. `bin/kdenlive_render` next to `bin/mcplive` — the `render` tool
   resolves the renderer as *setting → sibling binary → PATH*
   (`src/mcp/tools/render_tools.cpp`).
2. `melt` + MLT plugins (render jobs, timeline playback).
3. `ffmpeg`/`ffprobe` reachable (`media_analyze`, `render_validate`,
   audio loudness/extract spawn them).
4. Clean stdout in `--mcp`/`--mcp-bridge` mode (handled in
   `src/main.cpp`; wrappers/AppRun must not print banners).

Binary name is `mcplive` (target renamed; renderer stays
`kdenlive_render`, desktop `ultimate.quack.mcplive.desktop`,
Exec=mcplive, Icon=mcplive).

## AppImage — `appimage/build-appimage.sh`

linuxdeploy + linuxdeploy-plugin-qt + appimagetool over a normal install
tree. This is *not* how upstream builds its AppImage (Craft is); it is
the fork-local path that does not need KDE CI infrastructure. If the
fork ever gets Craft CI, prefer that and delete this script.

```sh
# 1. Build + install with MCP (default) into a staging prefix
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$PWD/stage/usr"
cmake --build build
cmake --install build

# 2. Package (needs linuxdeploy, linuxdeploy-plugin-qt, appimagetool)
PREFIX="$PWD/stage/usr" VERSION=dev \
  packaging/linux/appimage/build-appimage.sh

# 3. Smoke test: headless MCP over stdio must answer initialize on stdout
printf '%s\n' '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"smoke","version":"0"}}}' \
  | ./mcplive-dev-$(uname -m).AppImage --appimage-extract-and-run --mcp
```

Notes / known gaps:

- The script stages the **whole** install tree (`share/` data included:
  effects, profiles, lumas) and warns instead of failing when
  `ffmpeg`/`ffprobe`/`melt` are not in the prefix — on a bare host those
  MCP tools then fail until the host provides them. Bundling ffmpeg is a
  size/licensing decision, not made here.
- `QMAKE` must point at the Qt the binary was built against, or
  linuxdeploy-plugin-qt bundles the wrong Qt. Unverified against the
  fork's Qt ≥ 6.10 requirement.
- GUI mode + `--mcp-bridge`: AppImage mounts are per-process, but the
  bridge only needs the discovery file + local socket (see Flatpak
  section), both outside the mount, so two invocations of the same
  AppImage should find each other. Unproven.
- No update information (zsync) embedded; add `--updateinformation`
  once there is a release host.

## Flatpak — `flatpak/io.github.havaianasdestruido.mcplive.json`

Derived from the upstream nightly manifest (`.flatpak-manifest.json`):
same runtime (`org.kde.Platform` 6.11), same dependency modules
(reused via `../../flatpak/org.kde.kdenlive-dependencies.json`), same
finish-args. Differences are only: app id
`io.github.havaianasdestruido.mcplive` (so it can coexist with the
official `ultimate.quack.mcplive` install — final id follows the branding
decision), desktop suffix ` (mcplive)`, and explicit `-DBUILD_MCP=ON`.

```sh
flatpak install org.kde.Sdk   # once
flatpak-builder ~/flatpak-buildir \
  packaging/linux/flatpak/io.github.havaianasdestruido.mcplive.json --install
flatpak run io.github.havaianasdestruido.mcplive          # GUI
flatpak run io.github.havaianasdestruido.mcplive --mcp    # headless MCP, stdio
```

### MCP inside the Flatpak sandbox — the holes, honestly

Upstream finish-args already punch big holes (`--filesystem=host`,
`--share=network`, `--device=all`), because a video editor needs the
host filesystem. Consequences for MCP:

- **Headless `--mcp`**: works over stdio through `flatpak run`. Allowed
  roots (`MCPLIVE_MCP_ROOTS` / `_READ_ROOTS` / `_WRITE_ROOTS`, default
  cwd + home — `src/mcp/permissions.cpp`) see the *host* filesystem
  because of `--filesystem=host`. That means the sandbox adds **no**
  protection for MCP file access: allowed-roots are the only boundary,
  exactly as on a native install. Tightening to e.g.
  `--filesystem=home` or portal-based access would change editor
  behavior too; not done here, flagged for the security guide.
  Pass roots explicitly:
  `flatpak run --env=MCPLIVE_MCP_ROOTS=$HOME/Videos io.github... --mcp`
  (note: `$HOME` inside the sandbox is the real home with
  `--filesystem=host`; paths in tool calls are host paths).
- **GUI + `--mcp-bridge`**: the GUI publishes a discovery file
  `mcplive-mcp.json` (0600, contains the socket name + token) under
  `$XDG_RUNTIME_DIR` (`src/mcp/discovery.cpp`) and listens on a
  `QLocalServer` named `mcplive-mcp-<pid>` with `UserAccessOption`
  (`src/mcp/transport/localsockettransport.cpp`, `src/mcp/mcpgui.cpp`).
  Flatpak gives each app instance a private runtime dir and private
  `/tmp`, so:
  - bridge **inside** the same sandbox works:
    `flatpak run io.github.havaianasdestruido.mcplive --mcp-bridge`
    (same app id ⇒ same private dirs ⇒ discovery + socket visible);
  - bridge **outside** (a native `mcplive --mcp-bridge`, or an MCP
    client spawning one) will **not** find the discovery file or the
    socket. MCP clients must therefore be configured to spawn the
    `flatpak run ... --mcp-bridge` form. Exposing the runtime dir
    (`--filesystem=xdg-run/...`) to fix this would also expose the
    token file to anything that can read it — the token is the only
    credential on that socket, so this recipe deliberately does not.
- **`--mcp-http`**: loopback HTTP inside the sandbox is reachable from
  the host only because `--share=network` shares the host network
  namespace. That is an upstream finish-arg kept as-is; the MCP HTTP
  transport's own token + Origin/Host validation still applies, but
  "loopback" here means host loopback. Documented, not changed.
- **Render/transcribe subprocesses** (`kdenlive_render`, `melt`,
  `ffmpeg`, whisper backends) run inside the sandbox; with
  `--filesystem=host` their output paths are host paths, consistent
  with allowed-roots. The speech-to-text Python venv lives in the
  app's private data dir, so `transcribe` backends must be set up
  inside the Flatpak (Settings > Plugins), not reused from a native
  install.
- `TMPDIR=/var/tmp` (upstream finish-arg): render snapshot playlists
  and discovery fallback paths land there / in the private runtime
  dir, not host `/tmp`. Clients must not assume host `/tmp` paths
  returned by tools are host-visible — with `--filesystem=host`,
  `/var/tmp` *is* host-visible; the private runtime dir is not.

## Still to prove (acceptance checklist)

- [x] AppImage script runs end-to-end (31/12/2026, Arch container,
      linuxdeploy+qt plugin+appimagetool; needs flite+speech-dispatcher
      libs, QML_SOURCES_PATHS, NO_STRIP — all encoded in the script).
- [x] AppImage content smoke returns initialize (extract+shim, above).
- [ ] Clean-host AppImage run (glibc>=2.43); GUI opens; render job
      completes; decide melt/ffmpeg bundling (missing melt hung startup).
- [ ] Flatpak manifest builds with flatpak-builder (dependency modules
      unchanged from upstream nightly — if upstream's manifest moves,
      this one must be re-derived, not hand-patched).
- [ ] Flatpak: GUI with MCP enabled + `flatpak run ... --mcp-bridge`
      from an MCP client edits the open project; Ctrl+Z undoes.
- [ ] Flatpak: headless `--mcp` with explicit `MCPLIVE_MCP_ROOTS`
      refuses a path outside the roots (allowed-roots still enforced
      in-sandbox).
- [ ] Decide final app id / binary name with the branding decision;
      update manifest id + desktop suffix accordingly.
- [ ] Decide ffmpeg bundling (AppImage) and update-information host.
