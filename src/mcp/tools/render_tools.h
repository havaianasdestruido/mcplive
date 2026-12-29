/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the render tool (PLAN §6.7): presets / start / status /
 *  list / cancel.
 *
 *  start snapshots the project through RenderRequest::process()
 *  (immutable temp .mlt playlist) and launches kdenlive_render as a
 *  child QProcess, returning a job_id immediately — editing is never
 *  blocked. Progress arrives on the same local socket protocol the
 *  GUI RenderServer uses (org.kde.kdenlive-<pid>); when the GUI
 *  already owns that socket, progress is unavailable and status
 *  falls back to process exit + post-render ffprobe validation.
 *
 *  Safety: output_path must be inside the write allowed-roots,
 *  overwrite defaults to false and overwriting needs the
 *  confirm_token/elicitation flow, preset/custom params are
 *  validated against a whitelist (no target= output redirection).
 *  presets/status/list are read actions; start/cancel mutate.
 *  Must be called on the GUI thread; handlers run there too. */
void registerRenderTools(ToolRegistry &registry);

} // namespace Mcp
