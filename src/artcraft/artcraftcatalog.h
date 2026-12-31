// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include <QDir>
#include <QString>
#include <QStringList>
#include <QVector>
// ArtCraft suite catalog (discovery data, Phase 25). Apps from storytold org;
// each ships GUI + <app>-cli helper + MCP mode (`<app>-cli mcp`), launcher
// craft-ai-mcp gateway. Formats are the interchange formats MCPLive uses.
// Native project extensions (A09, shipped mime packages): fcproj/scraft/
// anicraft/tcraft/mcraft; json is not claimed by AniCraft (A01 fallback
// Craft Anything handles unclaimed types).
// primaryFormats: contested extensions this app must win over earlier
// catalog entries (pdf belongs to PdfCraft, not VectorCraft; mp4/mov to
// FilmCraft, not EffectCraft). Apps without primaryFormats keep plain
// first-match routing and stay launchable by id.
struct ArtCraftApp { QString id, name, cli; QStringList formats, kinds, primaryFormats{}; };
// Single static catalog: pointers returned by the lookup helpers below stay
// valid for the process lifetime. (Returning pointers into a temporary
// artCraftCatalog() copy was a heap-use-after-free, caught by ASan in a08.)
inline const QVector<ArtCraftApp> &artCraftCatalogRef() {
    static const QVector<ArtCraftApp> cat = {
        {"photocraft","PhotoCraft","photocraft-cli",{"png","jpg","psd","tiff"},{"image"}},
        {"lightcraft","LightCraft","lightcraft-cli",{"dng","raw","jpg","tiff"},{"image"}},
        {"vectorcraft","VectorCraft","vectorcraft-cli",{"svg","pdf","eps"},{"image","animation"}},
        {"figcraft","FigCraft","figcraft-cli",{"svg","png"},{"image"}},
        {"designcraft","DesignCraft","designcraft-cli",{"pdf","svg","png"},{"image"}},
        {"wordcraft","WordCraft","wordcraft-cli",{"docx","pdf"},{"title"}},
        {"deckcraft","DeckCraft","deckcraft-cli",{"pptx","pdf"},{"title"}},
        {"gridcraft","GridCraft","gridcraft-cli",{"xlsx","csv"},{"data"}},
        {"pdfcraft","PdfCraft","pdfcraft-cli",{"pdf"},{"title"},{"pdf"}},
        {"effectcraft","EffectCraft","effectcraft-cli",{"mp4","mov","png"},{"video","animation"}},
        {"filmcraft","FilmCraft","filmcraft-cli",{"fcproj","mp4","mov","mkv"},{"video"},{"mp4","mov"}},
        {"soundcraft","SoundCraft","soundcraft-cli",{"scraft","wav","mp3","flac"},{"audio"}},
        {"cadcraft","CADCraft","cadcraft-cli",{"dxf","dwg","svg"},{"image"}},
        {"anicraft","AniCraft","anicraft-cli",{"anicraft","fla","xfl","lottie","svg","mp4","gif"},{"animation"}},
        {"texturecraft","TextureCraft","texturecraft-cli",{"tcraft","png","tga"},{"image"}},
        {"materialcraft","MaterialCraft","materialcraft-cli",{"mcraft","mcmat","png","exr"},{"image"}},
        {"solidcraft","SolidCraft","solidcraft-cli",{"step","stl","obj"},{"3d"}},
        {"notecraft","NoteCraft","notecraft-cli",{"md","txt"},{"title"}},
        {"mailcraft","MailCraft","mailcraft-cli",{"eml"},{"data"}},
        {"craft-anything","Craft Anything","craft-anything-cli",{},{"any"}},
    };
    return cat;
}
inline QVector<ArtCraftApp> artCraftCatalog() { return artCraftCatalogRef(); }
inline const ArtCraftApp *artCraftAppById(const QString &id) {
    for (const auto &a : artCraftCatalogRef()) if (a.id == id) return &a;
    return nullptr;
}
// First catalog match wins for shared extensions (png/jpg -> PhotoCraft,
// svg/pdf -> VectorCraft, mp4 -> EffectCraft); callers that know the clip
// kind should pass an explicit app id instead. craft-anything deliberately
// has no formats: unknown extensions return nullptr rather than silently
// launching a generic app for e.g. an executable.
inline const ArtCraftApp *artCraftAppForExtension(const QString &ext) {
    // Accept "png", ".png", " PNG " alike; QFileInfo::suffix() gives the
    // first form, other callers hand over the rest.
    QString e = ext.trimmed().toLower();
    while (e.startsWith('.')) e.remove(0, 1);
    if (e.isEmpty()) return nullptr;
    if (e == QStringLiteral("jpeg")) e = QStringLiteral("jpg");
    else if (e == QStringLiteral("tif")) e = QStringLiteral("tiff");
    const auto &cat = artCraftCatalogRef();
    for (const auto &a : cat) if (a.primaryFormats.contains(e)) return &a;
    for (const auto &a : cat) if (a.formats.contains(e)) return &a;
    // Craft Anything declares kind "any" and no formats: it is the
    // fallback for file types no specialist claims.
    for (const auto &a : cat) if (a.kinds.contains(QStringLiteral("any"))) return &a;
    return nullptr;
}
// CLI lookup order mirrors ArtCraft launcher: $ART_CRAFT_CLI, ~/.local/bin,
// /usr/local/bin, /opt/homebrew/bin, /Applications/<App>.app/Contents/MacOS.
inline QStringList artCraftCliSearchDirs(const QString &home) {
    QStringList dirs;
    const QString clean = QDir::cleanPath(home.trimmed());
    if (!clean.isEmpty() && clean != QStringLiteral("."))
        dirs << (clean == QStringLiteral("/") ? QStringLiteral("/.local/bin")
                                              : clean + QStringLiteral("/.local/bin"));
    dirs << QStringLiteral("/usr/local/bin") << QStringLiteral("/opt/homebrew/bin");
    return dirs;
}
