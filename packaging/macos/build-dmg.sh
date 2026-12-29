#!/bin/bash
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# UNPROVEN sketch: bundle mcplive as Kdenlive.app + .dmg on macOS.
# Never executed. Assumes dependencies (Qt6/KF6/MLT/FFmpeg) already
# available via KDE Craft or a Homebrew prefix on CMAKE_PREFIX_PATH.
# See README.md in this directory.
set -euo pipefail

SRC="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${BUILD:-$SRC/build-macos}"
STAGE="${STAGE:-$SRC/stage-macos}"

cmake -S "$SRC" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$STAGE" \
    -DBUILD_MCP=ON
cmake --build "$BUILD"
cmake --install "$BUILD"

# Bundle Qt frameworks into the .app (KF6/MLT data may need manual copying;
# Craft's packager does this properly upstream - prefer it for releases).
APP="$(find "$STAGE" -maxdepth 3 -name 'Kdenlive.app' -o -maxdepth 3 -name 'kdenlive.app' | head -1)"
if [ -z "$APP" ]; then
    echo "No .app bundle found under $STAGE - check install layout" >&2
    exit 1
fi
macdeployqt "$APP" -verbose=1 || true

hdiutil create -volname "mcplive" -srcfolder "$APP" -ov -format UDZO \
    "$SRC/mcplive-macos.dmg"
echo "Wrote $SRC/mcplive-macos.dmg (unsigned, unnotarized, untested)"
