// A09: extension routing for the real video/audio ArtCraft apps, checked
// through the public catalog interface. Oracle: each app's shipped mime
// package (share/mime/packages/ai.storyteller.<app>.xml in the official
// storytold release tarball) for native project extensions.
// Build: g++ -std=c++17 -fPIC -Isrc/artcraft \
//   tests/artcraft/test_catalog_video_audio.cpp \
//   $(pkg-config --cflags --libs Qt6Core)
#include "artcraftcatalog.h"
#include <cstdio>
static int fails = 0, checks = 0;
static void expect(const char *ext, const char *wantId) {
    ++checks;
    const ArtCraftApp *a = artCraftAppForExtension(QString::fromLatin1(ext));
    const QString got = a ? a->id : QStringLiteral("<null>");
    const bool ok = wantId ? (a && a->id == QLatin1String(wantId)) : !a;
    if (!ok) {
        ++fails;
        std::printf("FAIL .%s -> %s (want %s)\n", ext, qPrintable(got),
                    wantId ? wantId : "<null>");
    }
}
int main() {
    // Native project extensions (mime packages of the real releases).
    expect("fcproj", "filmcraft");
    expect("scraft", "soundcraft");
    expect("anicraft", "anicraft");
    expect("fla", "anicraft");
    expect("xfl", "anicraft");
    expect("lottie", "anicraft");
    expect("tcraft", "texturecraft");
    expect("mcraft", "materialcraft");
    expect("mcmat", "materialcraft");
    // Generic data must not be claimed by an animation app.
    expect("json", "craft-anything"); // A01 fallback, not AniCraft
    // Interchange formats already routed keep working.
    expect("gif", "anicraft");
    expect("tga", "texturecraft");
    expect("exr", "materialcraft");
    expect("wav", "soundcraft");
    expect("mkv", "filmcraft");
    std::printf("%s %d/%d\n", fails ? "FAIL" : "ok", checks - fails, checks);
    return fails ? 1 : 0;
}
