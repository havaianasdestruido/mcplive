/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

namespace Mcp {

/** @brief Register sequence CRUD and bin write tools.
 *
 * Tools:
 *  - `sequences` (action list|get|create|delete|rename|activate|set_active)
 *    — superset of the Phase 1 read tool of the same name; registering it
 *    replaces the read definition in place, so list/get keep working.
 *  - `bin_import` (files/folders, allowed-roots checked, waits for clips
 *    to finish loading up to a timeout).
 *  - `bin_edit` (action rename|move|delete|create_folder).
 *
 * Every mutation runs through runMutation() (one named undo step,
 * dry_run, expected_revision, permission gate). Destructive actions
 * (sequences delete, bin_edit delete) require the confirm_token flow:
 * a call without a token returns a summary plus a token and changes
 * nothing; repeating the call with that token performs the deletion.
 *
 * Sequence deletion mirrors upstream: it is NOT undoable (the GUI warns
 * and clears the undo stack, because stack entries reference the deleted
 * timeline model). The result says so explicitly.
 *
 * Handlers must be called on the GUI/main thread.
 */
void registerBinWriteTools(ToolRegistry &registry);

} // namespace Mcp
