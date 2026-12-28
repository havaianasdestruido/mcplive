/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp {

class ToolRegistry;

/** Edit workflow tools (Phase 5, A6): the compound `edit_workflow`
 *  tool — remove_silences (explicit ranges or ffmpeg silencedetect,
 *  ripple-extract on every track), rough_cut (ordered segments from a
 *  transcript/segment list), sync_audio (manual offset against a
 *  reference clip) and batch_transitions (mix at every adjacent cut).
 *  Every action runs through runMutation(): one named undo step,
 *  dry_run returns the detailed plan without applying, expected_revision
 *  and rollback come from the framework. remove_silences is destructive
 *  (name prefix) and goes through the confirm_token flow. */
void registerWorkflowTools(ToolRegistry &registry);

} // namespace Mcp
