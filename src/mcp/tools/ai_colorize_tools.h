/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_colorize` tool (Phase 15): colorize a black-and-white
 *  clip with a local AI model as an async job. Actions: backends
 *  (detection report); start {bin_id|path, backend?, model?,
 *  output_path?, start_frame?, end_frame?, render_factor?, input_size?,
 *  temporal?, temporal_strength?, crf?, include_audio?, add_to_bin?,
 *  folder_id?} -> {job_id}; status {job_id}; result {job_id}; cancel
 *  {job_id}. Frame arguments/results are integer frames at the project
 *  fps, relative to the start of the source file.
 *
 *  Backends, in autodetect order: DDColor (piddnad/DDColor checkout,
 *  scripts/infer.py; home from MCPLIVE_DDCOLOR_HOME or ~/DDColor, python
 *  from MCPLIVE_DDCOLOR_PYTHON/venv/PATH, model name ddcolor_* or a local
 *  checkpoint via "model" path / MCPLIVE_DDCOLOR_MODEL) and DeOldify
 *  (jantic/DeOldify checkout; MCPLIVE_DEOLDIFY_HOME or ~/DeOldify,
 *  MCPLIVE_DEOLDIFY_PYTHON, models/Colorize{Artistic,Stable}_gen.pth).
 *  When neither is installed, start fails with an honest no_backend
 *  error teaching how to install one; it never fabricates color.
 *
 *  Pipeline (QProcess chain on the GUI thread, work in subprocesses):
 *  ffprobe -> ffmpeg frame extraction (PNG sequence) -> backend
 *  colorizes every frame -> optional chroma-only temporal smoothing
 *  (ffmpeg tmix on the U/V planes, luma untouched, against per-frame
 *  color flicker) -> ffmpeg encode (H.264 MP4, original audio muxed
 *  back) -> the result is imported as a NEW bin clip in one undoable
 *  step (ClipCreator::createClipFromFile + pushUndo, like bin_import).
 *  The source clip/file is never modified and an existing output file
 *  is never overwritten. Jobs mirror into the generic JobRegistry
 *  (kind "ai_colorize"), so `jobs` list/status/cancel work too. */
void registerAiColorizeTools(ToolRegistry &registry);

} // namespace Mcp
