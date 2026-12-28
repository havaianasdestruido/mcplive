/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the transition/composition write tool: transition_edit.
 *  Same-track mixes (crossfade/luma between adjacent clips) and
 *  between-track compositions, every mutation through runMutation
 *  (one named undo step, dry_run, expected_revision, permission
 *  gate). Removing a mix/composition is destructive and requires a
 *  confirm_token obtained from a prior call without one.
 *  composition_id is persistent (kdenlive:mcp_id, minted lazily on
 *  mutation-side exposure). Must be called on the GUI thread;
 *  handlers must be invoked there too. */
void registerTransitionsWriteTools(ToolRegistry &registry);

} // namespace Mcp
