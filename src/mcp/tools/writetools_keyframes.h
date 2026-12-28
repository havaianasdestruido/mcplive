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
 *  permission gate); list is read-only. Frames are integers relative
 *  to the clip start. Must be called on the GUI thread. */
void registerKeyframesWriteTools(ToolRegistry &registry);

} // namespace Mcp
