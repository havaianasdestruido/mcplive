/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the QC read tool: qc_report (PLAN.md section 6.6).
 *  Read-only pre-export checks over one sequence: timeline gaps and
 *  overlaps, flash frames (1-2 frame clips), missing/offline media,
 *  overlapping or out-of-range subtitles, titles outside the 5%
 *  safe area, total duration vs an optional target, and audio
 *  sanity (silent clip on an audio track, extreme volume). Every
 *  issue teaches the fix. Works in read-only permission mode and
 *  headless; never mints ids or touches producers. Must be called
 *  on the GUI thread; handler too. */
void registerQcTools(ToolRegistry &registry);

} // namespace Mcp
