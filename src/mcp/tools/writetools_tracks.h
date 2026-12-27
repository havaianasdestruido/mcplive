/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the track/guide write tools: track_edit, guides.
 *  Every mutation runs through runMutation (one named undo step,
 *  dry_run, expected_revision, permission gate). Track removal is
 *  destructive and requires a confirm_token obtained from a prior
 *  call without one. Must be called on the GUI thread; handlers must
 *  be invoked there too. */
void registerTrackWriteTools(ToolRegistry &registry);

} // namespace Mcp
