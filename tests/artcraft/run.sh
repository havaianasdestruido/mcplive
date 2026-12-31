#!/bin/sh
# Build + run A04 round-trip tests.
#   ./run.sh [header-dir]   default: ../src/artcraft (patched copy)
# Point header-dir at the phase27-28 repo src/artcraft to reproduce the
# original failures. Disk-full cases run in a user+mount namespace with a
# 64K tmpfs (real ENOSPC); skipped with a note if unshare is unavailable.
set -u
cd "$(dirname "$0")"
# Default header dir: ../src/artcraft in the A04 folder, ../../src/artcraft
# when installed as tests/artcraft/ inside the repo.
if [ $# -ge 1 ]; then HDR="$1";
elif [ -f ../src/artcraft/artcraftroundtrip.h ]; then HDR=../src/artcraft;
else HDR=../../src/artcraft; fi
BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT
MOC=/usr/lib/qt6/libexec/moc
EXTRA=""
# Original header pulls in the QObject launcher; patched one does not.
if grep -q 'artcraftlauncher' "$HDR/artcraftroundtrip.h"; then
    "$MOC" "$HDR/artcraftlauncher.h" -o "$BUILD/moc_launcher.cpp" || exit 2
    EXTRA="$BUILD/moc_launcher.cpp"
fi
g++ -std=c++17 -fPIC -Wall -I"$HDR" $(pkg-config --cflags Qt6Core Qt6Gui) \
    test_roundtrip.cpp $EXTRA -o "$BUILD/test_roundtrip" \
    $(pkg-config --libs Qt6Core Qt6Gui) || exit 2

"$BUILD/test_roundtrip"
RC=$?

# ---- simulated disk full: 64K tmpfs, edited file lives outside it ----
if unshare -rm true 2>/dev/null; then
    MNT="$BUILD/mnt"; mkdir -p "$MNT"
    head -c 1048576 /dev/zero > "$BUILD/big-edited.png"
    printf 'tiny' > "$BUILD/tiny-edited.png"
    unshare -rm sh -c '
        mount -t tmpfs -o size=64k tmpfs "$1" || exit 2
        "$2" diskfull-copy "$1" "$3"
    ' _ "$MNT" "$BUILD/test_roundtrip" "$BUILD/big-edited.png" || RC=1
    # History write on a nearly-full disk: big valid history + filler.
    unshare -rm sh -c '
        mount -t tmpfs -o size=64k tmpfs "$1" || exit 2
        printf ORIGINAL > "$1/clip.png"
        python3 -c "
import json,sys
pad=\"x\"*30000
hist=[{\"version\":\"/old/clip.v2.png\",\"app\":\"photocraft\",\"at\":\"2020-01-01T00:00:00Z\",\"pad\":pad}]
open(sys.argv[1],\"w\").write(json.dumps(hist))" "$1/clip.png.artcraft-history.json"
        # leave ~8K free: version copy (4B, one tmpfs page) fits, history rewrite (30K) cannot
        free_kb=$(df -k --output=avail "$1" | tail -1)
        dd if=/dev/zero of="$1/filler" bs=1024 count=$((free_kb - 8)) 2>/dev/null
        "$2" diskfull-history "$1" "$3"
    ' _ "$MNT" "$BUILD/test_roundtrip" "$BUILD/tiny-edited.png" || RC=1
else
    echo "SKIP diskfull cases (unshare -rm unavailable)"
fi
exit $RC
