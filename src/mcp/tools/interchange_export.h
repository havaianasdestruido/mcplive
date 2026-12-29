/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonObject>

namespace Mcp {

class ToolRegistry;
struct ToolResult;

/** Handler for interchange action "export_otio" (Phase 6, PLAN.md
 *  section 6.7). Exported separately so the main agent can merge it
 *  with the import side (a4) into ONE "interchange" tool:
 *  ToolRegistry::addTool replaces a same-name tool, so registering
 *  export and import independently would clobber each other.
 *  Dispatch on args["action"] == "export_otio" to this function.
 *
 *  Exports one sequence (active by default, or sequence_id) to an
 *  OpenTimelineIO .otio file via the linked OTIO C++ library,
 *  mirroring upstream OtioExport (track order V...,A...; gaps and
 *  mixes as OTIO Gap/Transition; guides and clip markers as OTIO
 *  markers) and adding metadata.kdenlive.mcp ids (sequence/track/
 *  clip/bin, existing persistent ids only -- never mints, never
 *  mutates the project). Args: path (required, allowed-roots
 *  write), sequence_id?, overwrite? (default false; overwriting an
 *  existing file additionally needs the confirm_token flow).
 *  Returns {path, sequence_id, track_count, clip_count,
 *  duration_frames, fps, overwrites_existing}. */
ToolResult handleInterchangeExport(const QJsonObject &args);

/** Register the interchange tool with only the export_otio action.
 *  NOTE for integration: if a4 registers its own "interchange"
 *  tool, the later registration replaces this one -- merge both
 *  handlers into a single ToolDef instead (see REPORT.md). */
void registerInterchangeExportTools(ToolRegistry &registry);

} // namespace Mcp
