/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

class ToolRegistry;

/** Clip write tools (Phase 2, A6): clip_insert, clip_move, clip_trim,
 *  clip_split, clip_remove, clip_edit, timeline_batch, and history
 *  undo/redo actions. Every mutation runs through runMutation()
 *  (transaction.h): one named undo step, dry_run, expected_revision,
 *  rollback on failure. Destructive clip_remove requires the
 *  confirm_token flow from permissions.h. */
void registerClipWriteTools(ToolRegistry &registry);

} // namespace Mcp
