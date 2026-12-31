/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_separate` tool (Phase 15): AI audio source
 *  separation (voice/music/stems) as an async job.
 *
 *  Actions: backends (real detection report); start {bin_id|path,
 *  backend?, model?, stems?, format?, device?, output_dir?,
 *  in_frame?/out_frame?, add_to_bin?, folder_id?,
 *  place_on_timeline?, sequence_id?, track_id?, frame?,
 *  timeout_seconds?} -> {job_id}; status {job_id}; result {job_id}
 *  -> stems[{stem,path,bin_id?,timeline_clip_id?,track_id?,
 *  start_frame?,duration_frames?}]; cancel {job_id} (the generic
 *  `jobs` tool cancel works too, via the JobRegistry callback).
 *
 *  Backends are external CLIs detected on PATH (or via the
 *  MCPLIVE_DEMUCS / MCPLIVE_SPLEETER / MCPLIVE_UVR environment
 *  overrides naming an executable): Demucs (`demucs`, 4 stems, 6 with
 *  htdemucs_6s, vocals+instrumental via --two-stems), Spleeter
 *  (`spleeter separate`, 2/4/5 stems) and UVR models through the
 *  `audio-separator` CLI (vocals/instrumental; the UVR GUI itself
 *  ships no CLI). When none is installed, start fails with an honest
 *  no_backend error teaching how to install one; it never fabricates
 *  stems. First run of a backend may download its model.
 *
 *  The job chain is ffmpeg extract (44.1 kHz stereo WAV, optional
 *  integer-frame source range) -> separator CLI -> stem files moved
 *  to output_dir as <source-base>-<stem>.<format>. By default stems
 *  are imported into the project bin (one undo step, existing bin
 *  clips for the same file are reused); with place_on_timeline they
 *  are also inserted at `frame` on successive unlocked audio tracks
 *  starting at track_id (one more undo step, normal edit mode: an
 *  occupied span fails that stem with a warning, never overwrites
 *  timeline clips). Overwriting existing stem files on disk needs
 *  the confirm_token flow. Handlers run on the GUI thread; the job
 *  itself is a QProcess chain mirrored into JobRegistry
 *  (kind "ai_separate") for progress/cancel. */
void registerAiSeparateTools(ToolRegistry &registry);

} // namespace Mcp
