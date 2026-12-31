// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
#include "artcraftlauncher.h"
#include <QFileInfo>
#include <QStringList>
// GUI wiring glue for the ArtCraft headers (stability area A18).
// Before this, catalog/discovery were only reached through the MCP proxy
// tool and ArtCraftLauncher/artcraftroundtrip had no caller at all in
// settings/menu/bin/timeline. This header is the single entry point those
// surfaces use, mirroring GlaxnimateLauncher::instance() for animation.
//
// Build requirement: ArtCraftLauncher is Q_OBJECT and header-only (no
// .cpp), so including this header is not enough -- artcraftlauncher.h must
// be listed in the target sources so AUTOMOC generates its moc output,
// otherwise linking fails with undefined vtable/fileEdited (proven by
// tests/probe_moc.cpp in the A18 report). src/CMakeLists.txt does that.
//
// Round-trip versioning (artcraftroundtrip.h) is deliberately NOT wired
// here: fileEdited currently reloads the same bin clip in place, like
// Glaxnimate/external editors. Importing the edit back as a new .vN clip
// is a product decision and should land with the A04 round-trip fixes.
inline ArtCraftLauncher &artCraftLauncher()
{
    static ArtCraftLauncher launcher;
    return launcher;
}
// App that would open this file by extension, or nullptr when no ArtCraft
// app claims the extension. Used to enable/disable GUI actions honestly
// instead of offering a menu entry that always errors.
inline const ArtCraftApp *artCraftAppForFile(const QString &path)
{
    if (path.isEmpty()) {
        return nullptr;
    }
    return artCraftAppForExtension(QFileInfo(path).suffix());
}
inline bool artCraftCanOpen(const QString &path)
{
    return artCraftAppForFile(path) != nullptr;
}
// Launch the matching ArtCraft app on path and watch it for edits
// (ArtCraftLauncher::fileEdited). Returns an error string, empty on
// success -- same contract as ArtCraftLauncher::openFile.
inline QString artCraftOpenFile(const QString &path)
{
    if (path.isEmpty()) {
        return QStringLiteral("No file to open in ArtCraft");
    }
    return artCraftLauncher().openFile(path);
}
// One line per catalog app for the settings page: where it was found, or
// an honest not-installed marker. Discovery only, no settings value is
// invented here; $ART_CRAFT_CLI/PATH lookup stays in artcraftdiscovery.h.
inline QStringList artCraftInstallSummary()
{
    QStringList lines;
    for (const ArtCraftInstall &install : discoverArtCraft()) {
        if (!install.cliPath.isEmpty()) {
            lines << install.app.name + QStringLiteral(": ") + install.cliPath;
        } else if (!install.guiPath.isEmpty()) {
            lines << install.app.name + QStringLiteral(": ") + install.guiPath;
        } else {
            lines << install.app.name + QStringLiteral(": not installed");
        }
    }
    return lines;
}
