/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the read-only media_analyze tool (scenes, silence, beats;
 *  transcription is gated to Phase 6 and errors clearly). Analysis runs
 *  ffmpeg as a subprocess on the source file (same pattern as
 *  audio_edit loudness); nothing in the project is mutated, so the tool
 *  works in read-only permission mode. Results are integer frames at
 *  the project fps plus seconds. Must be called on the GUI thread;
 *  handlers must be invoked there too. */
void registerAnalyzeTools(ToolRegistry &registry);

} // namespace Mcp
