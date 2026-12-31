/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the keyframes tool: set/list/remove/move keyframes on an
 *  effect parameter of a timeline clip. Mutations run through
 *  runMutation (one named undo step, dry_run, expected_revision,
 *  permission gate); list is read-only (paginated, capped echo) and
 *  remove is destructive (confirm_token). Frames are integers
 *  relative to the clip start, 0..clip duration-1; values are raw MLT
 *  units, with rect/point/color string forms. GUI thread only. */
void registerKeyframesWriteTools(ToolRegistry &registry);

} // namespace Mcp
