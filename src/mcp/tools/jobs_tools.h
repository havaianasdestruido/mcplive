/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp
{

class ToolRegistry;

/** Register the jobs tool (PLAN.md §6.7): list/status/cancel over the
 *  async JobRegistry (render, proxy, transcode, analysis,
 *  transcription). list/status are read-only; cancel stops queued or
 *  running work. Cancel is NOT classified destructive (no project data
 *  is lost, the job record stays queryable), so it needs no
 *  confirm_token, but it is not a read action either: read-only
 *  permission mode refuses it. Must be called on the GUI thread. */
void registerJobsTools(ToolRegistry &registry);

} // namespace Mcp
