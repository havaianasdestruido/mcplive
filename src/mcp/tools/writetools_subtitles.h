/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the subtitles tool: list, import (SRT/WebVTT/ASS/SBV),
 *  export (SRT + WebVTT),
 *  add/update/remove cues and basic style editing on the sequence's
 *  SubtitleModel. Mutations run through runMutation (one named undo
 *  step, dry_run, expected_revision, permission gate); remove and
 *  export-overwrite are destructive and need a confirm_token from a
 *  first call (dry_run previews without one). Import also accepts
 *  ASS/SBV; export is SRT/WebVTT only, chronological and escaped.
 *  from_transcription is a Phase 6 job and errors clearly.
 *  Integration note: add "subtitles" to compoundTools in
 *  permissions.cpp so list is allowed in read-only mode.
 *  Must be called on the GUI thread; handlers run there too. */
void registerSubtitlesWriteTools(ToolRegistry &registry);

} // namespace Mcp
