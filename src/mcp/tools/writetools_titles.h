/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the title write tool: title_edit (create/update/get).
 *  Titles are real editable bin clips (ClipType::Text, mlt_service
 *  "kdenlivetitle", document in the "xmldata" producer property),
 *  never rasterized images: after create, insert with clip_insert and
 *  re-edit any time with action "update" -- no titler dialog involved,
 *  so it works headless. Mutations run through runMutation (one named
 *  undo step, dry_run, expected_revision, permission gate); "get" is a
 *  plain read. Update rewrites only the fields passed (subtitle_text
 *  "" clears, no-op reports changed:false); fields that do not apply
 *  to the action are errors. Must be called on the GUI thread. */
void registerTitlesWriteTools(ToolRegistry &registry);

} // namespace Mcp
