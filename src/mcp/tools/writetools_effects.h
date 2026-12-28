/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the effect write tool: effect_edit.
 *  Actions: list, add, update, remove, reorder, copy, preset_list,
 *  preset_apply, preset_save, set_transform, set_color. Targets are a
 *  timeline clip (clip_id) or track (track_id); effect instances are
 *  addressed by persistent effect:<uuid> id (kdenlive:mcp_id on the
 *  MLT filter) or by stack index. Every mutation runs through
 *  runMutation (one named undo step, dry_run, expected_revision,
 *  permission gate); remove is destructive and needs a confirm_token
 *  from a prior call. Parameter values are validated against the
 *  EffectsRepository catalog and invalid values are refused with an
 *  error teaching the valid range/type/default. Must be called on the
 *  GUI thread; handlers must be invoked there too. */
void registerEffectsWriteTools(ToolRegistry &registry);

} // namespace Mcp
