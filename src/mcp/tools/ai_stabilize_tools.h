/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_stabilize` tool (Phase 15): video stabilization as
 *  an async job over the stabilizers that already ship with the editor
 *  stack -- MLT `vidstab` (the GUI's Stabilize clip job: melt analysis
 *  pass producing a .trf + a .mlt wrapper clip), frei0r
 *  `bigsh0t_stabilize_360` (360 footage only, explicit opt-in), and
 *  ffmpeg `vidstabdetect`/`vidstabtransform` / `deshake` when the
 *  installed ffmpeg was built with libvidstab. No ML/AI stabilization
 *  model exists in this codebase (SAM automask segments, the OpenCV
 *  tracker tracks objects; neither stabilizes), and Gyroflow is only
 *  detected, never claimed: with no usable backend, start fails with
 *  an honest no_backend error instead of fabricating a result.
 *
 *  Actions: backends (detection report); start {bin_id|path|clip_id,
 *  backend?, output_mode? (new_clip|effect|file), smoothness? 0..100,
 *  crop_mode? (zoom|black|keep), rolling_shutter?, shakiness?,
 *  accuracy?, in_frame?/out_frame? (integer frames), output_path?,
 *  analysis_path?} -> {job_id}; status/result/cancel {job_id}.
 *  output_mode=effect (clip_id only) applies the analyzed vidstab/bigsh0t
 *  effect to the timeline clip as one undo step when the job finishes;
 *  output_mode=new_clip adds the stabilized file to the bin (one undo step,
 *  never replaces the source). Jobs mirror into the generic
 *  JobRegistry (kind "stabilization"), so `jobs` list/cancel work too.
 *  Handlers run on the GUI thread; the work is a melt/ffmpeg QProcess
 *  chain. */
void registerAiStabilizeTools(ToolRegistry &registry);

} // namespace Mcp
