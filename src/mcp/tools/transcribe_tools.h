/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `transcribe` tool (Phase 6): speech-to-text as an async
 *  job. Actions: start {bin_id|path, language?, model?, backend?} ->
 *  {job_id}; status {job_id}; result {job_id} -> segments in integer
 *  frames at the project fps; cancel {job_id}; backends (detection
 *  report). Backends, in order: Kdenlive's own Whisper/Vosk Python
 *  interfaces (Settings > Plugins, same scripts/models as the speech
 *  dialog), whisper.cpp CLI (whisper-cli/whisper-cpp) with a ggml model,
 *  OpenAI whisper CLI. When none is installed/configured, start fails
 *  with an honest no_backend error teaching how to install one; it
 *  never fabricates a transcript. Nothing in the project is mutated
 *  (segments are data; subtitles from_transcription applies them), so
 *  the tool is read-only. Handlers run on the GUI thread; the job
 *  itself is a QProcess chain (ffmpeg extract -> recognizer). */
void registerTranscribeTools(ToolRegistry &registry);

} // namespace Mcp
