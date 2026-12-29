/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QJsonObject>

namespace Mcp {

class ToolRegistry;
struct ToolResult;

/** Interchange import (Phase 6, A4): the `interchange` tool action
 *  `import_otio`. The .otio file is untrusted JSON: size/type/range
 *  validated, media paths canonicalized against the read allowed-roots,
 *  missing media reported in missing[] instead of failing the import.
 *  Media goes to the bin and clips are laid on tracks (created when the
 *  sequence lacks enough of a kind) through the timeline model inside
 *  runMutation(): one named undo, dry_run returns the full plan
 *  (tracks/clips/duration/missing/skipped) without touching anything.
 *  Simple OTIO transitions between touching clips become same-track
 *  mixes; anything else lands in skipped[] with a reason.
 *
 *  NOTE for integration: A3 (export) also registers a tool named
 *  "interchange" and ToolRegistry replaces same-name tools. The main
 *  agent must merge both handlers into one registration (dispatch on
 *  action) — interchangeImport() below is exported for exactly that. */
void registerInterchangeImportTools(ToolRegistry &registry);

/** Handler for action=import_otio (also usable by a merged
 *  interchange dispatcher). */
ToolResult interchangeImport(const QJsonObject &args);

} // namespace Mcp
