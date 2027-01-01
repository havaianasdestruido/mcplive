#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# Build a mcplive AppImage from an already-built install tree.
#
# STATUS: recipe, NOT yet proven end-to-end (Phase 7). Upstream MCPLive
# AppImages are produced by KDE Craft (see dev-docs/packaging.md and
# .gitlab-ci.yml appimage-qt6 template), not by linuxdeploy. This script is
# the fork-local alternative for producing a testable artifact without the
# Craft infrastructure; treat the first successful run + smoke test below
# as the proof, and record the result in ../README.md.
#
# Inputs (env):
#   PREFIX     install prefix of a BUILD_MCP=ON build (default: /usr/local)
#              i.e. the tree `cmake --install build --prefix "$PREFIX"` made,
#              containing bin/mcplive, bin/kdenlive_render, share/applications
#   VERSION    version string for the file name (default: dev)
#   OUTDIR     where the .AppImage lands (default: .)
# Tools required on PATH (or set LINUXDEPLOY / APPIMAGETOOL):
#   linuxdeploy, linuxdeploy-plugin-qt, appimagetool
#   https://github.com/linuxdeploy/linuxdeploy
#   https://github.com/linuxdeploy/linuxdeploy-plugin-qt
#
# The MCP server needs no extra payload: it is compiled into kdenliveLib
# (BUILD_MCP, default ON). What packaging must guarantee is:
#   1. bin/kdenlive_render next to bin/mcplive (render tool resolves the
#      renderer as sibling binary -> PATH; see src/mcp/tools/render_tools.cpp)
#   2. melt + MLT plugins reachable (render + timeline playback)
#   3. ffmpeg/ffprobe on PATH or bundled (media_analyze, render_validate,
#      audio loudness/extract spawn them as subprocesses)
#   4. stdout stays clean in --mcp mode (already handled in src/main.cpp;
#      AppRun must not print banners -- linuxdeploy's does not)

set -euo pipefail

PREFIX="${PREFIX:-/usr/local}"
VERSION="${VERSION:-dev}"
OUTDIR="${OUTDIR:-.}"
LINUXDEPLOY="${LINUXDEPLOY:-linuxdeploy}"
APPIMAGETOOL="${APPIMAGETOOL:-appimagetool}"
ARCH="$(uname -m)"

fail() { echo "build-appimage: $*" >&2; exit 1; }

[ -x "$PREFIX/bin/mcplive" ] || fail "no $PREFIX/bin/mcplive -- build+install first (BUILD_MCP=ON, the default)"
[ -x "$PREFIX/bin/kdenlive_render" ] || fail "no $PREFIX/bin/kdenlive_render -- MCP render tool would fail to start jobs"
command -v "$LINUXDEPLOY" >/dev/null || fail "linuxdeploy not found (set LINUXDEPLOY=path)"
command -v "$APPIMAGETOOL" >/dev/null || fail "appimagetool not found (set APPIMAGETOOL=path)"

DESKTOP="$PREFIX/share/applications/ultimate.quack.mcplive.desktop"
[ -f "$DESKTOP" ] || fail "no $DESKTOP in install tree"
ICON="$PREFIX/share/icons/hicolor/256x256/apps/mcplive.png"
[ -f "$ICON" ] || ICON="$(find "$PREFIX/share/icons" -name 'mcplive.png' | sort | tail -1)"
[ -n "${ICON:-}" ] && [ -f "$ICON" ] || fail "no mcplive.png icon in install tree"

# ffmpeg/ffprobe: warn, do not bundle silently-wrong. linuxdeploy only
# bundles libraries of executables it is told about; pass them explicitly
# when present in the prefix so analyze/validate work on bare systems.
EXTRA_EXEC=()
for tool in ffmpeg ffprobe melt; do
    if [ -x "$PREFIX/bin/$tool" ]; then
        EXTRA_EXEC+=(--executable "$PREFIX/bin/$tool")
    else
        echo "build-appimage: WARNING $tool not in $PREFIX/bin -- MCP tools that spawn it" >&2
        echo "  (media_analyze, render_validate, render via melt) will need it on the host PATH" >&2
    fi
done

APPDIR="$(mktemp -d)/mcplive.AppDir"
mkdir -p "$APPDIR"
# Stage the whole install tree: MCPLive needs its share/ data (effects,
# profiles, lumas, translations) at runtime, not just the binary.
cp -a "$PREFIX/." "$APPDIR/usr/"

export QMAKE="${QMAKE:-qmake6}"
# The app's own QML module (org.kde.kdenlive) lives in the install tree,
# not in Qt's qml dir: point the qt plugin's QML scanner at it or it
# hard-fails with "Missing qml module: org.kde.kdenlive".
export QML_SOURCES_PATHS="${QML_SOURCES_PATHS:-$PREFIX/lib/qml}"
# linuxdeploy's bundled strip is too old for .relr.dyn sections in
# current Arch libraries and fails the whole plugin run; skip strip.
export NO_STRIP="${NO_STRIP:-1}"
# linuxdeploy-plugin-qt needs to find the Qt the binary was built against.
# If Qt lives outside the prefix, point QMAKE at that Qt's qmake6.
# linuxdeploy-plugin-qt deploys the Qt texttospeech flite plugin when the
# binary links QtTextToSpeech, and hard-fails if libflite.so.1 is absent
# (optional qt6-speech dependency on Arch). Fail early with the fix
# instead of a cryptic plugin error; --exclude-library does not reach
# the qt plugin (verified 31/12/2026).
for _lib in libflite.so libspeechd.so; do
    if ! ldconfig -p 2>/dev/null | grep -q "$_lib" && [ -z "${LD_LIBRARY_PATH:-}" ]; then
        fail "$_lib not found -- install flite + speech-dispatcher (qt6-speech optional deps) or set LD_LIBRARY_PATH to dirs containing them"
    fi
done
"$LINUXDEPLOY" \
    --appdir "$APPDIR" \
    --executable "$APPDIR/usr/bin/mcplive" \
    --executable "$APPDIR/usr/bin/kdenlive_render" \
    "${EXTRA_EXEC[@]}" \
    --desktop-file "$DESKTOP" \
    --icon-file "$ICON" \
    --plugin qt

# linuxdeploy rewrites the desktop Exec to the AppRun entry; keep the
# binary name `mcplive` inside (branding decision is Phase 7/a13, and
# --mcp/--mcp-bridge are flags on this same binary).
mkdir -p "$OUTDIR"
# RUNTIME_FILE: pre-downloaded type2 runtime for offline/firewalled
# build hosts (appimagetool otherwise downloads it from GitHub).
APPIMAGETOOL_ARGS=()
[ -n "${RUNTIME_FILE:-}" ] && APPIMAGETOOL_ARGS+=(--runtime-file "$RUNTIME_FILE")
OUTPUT="$OUTDIR/mcplive-$VERSION-$ARCH.AppImage" \
    "$APPIMAGETOOL" "${APPIMAGETOOL_ARGS[@]}" "$APPDIR" "$OUTDIR/mcplive-$VERSION-$ARCH.AppImage"

echo "Built $OUTDIR/mcplive-$VERSION-$ARCH.AppImage"
echo "Smoke test (must print a JSON-RPC initialize result, nothing else on stdout):"
echo "  printf '%s\\n' '{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},\"clientInfo\":{\"name\":\"smoke\",\"version\":\"0\"}}}' | $OUTDIR/mcplive-$VERSION-$ARCH.AppImage --appimage-extract-and-run --mcp"
