/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_upscale` tool (Phase 15): AI upscaling of a bin clip
 *  or media file (video or still image) as an async job. Actions:
 *  backends (detection report); start {bin_id|path, scale 2|4, backend?,
 *  model?, output_path?, denoise?, tile?, gpu_id?, max_frames?,
 *  add_to_bin?, overwrite?, dry_run?} -> {job_id, estimate, warnings};
 *  status/result/cancel {job_id}.
 *
 *  Backends are external ncnn/Vulkan CLIs detected on the machine, never
 *  downloaded or faked: Real-ESRGAN (realesrgan-ncnn-vulkan + models/<name>.param
 *  next to the binary, or MCPLIVE_REALESRGAN_PATH / MCPLIVE_REALESRGAN_MODELS)
 *  and waifu2x (waifu2x-ncnn-vulkan + models-* dirs, or MCPLIVE_WAIFU2X_PATH /
 *  MCPLIVE_WAIFU2X_MODELS). A backend counts as available only when both the
 *  binary and at least one model are actually present. With none installed,
 *  start fails with an honest no_backend error teaching how to install one;
 *  it never falls back to a plain ffmpeg scale pretending to be AI.
 *
 *  Pipeline (QProcess chain on the GUI thread, mirrored into JobRegistry
 *  like transcribe/render): ffmpeg extracts PNG frames to a temp dir, the
 *  ncnn binary upscales the frame directory (progress = finished frames),
 *  ffmpeg re-encodes (audio copied from the source) to a temp file that is
 *  moved to output_path only on success, so cancel/failure never leaves a
 *  partial output and the source is never touched. On completion the result
 *  is imported into the bin as a NEW clip (same folder as the source clip)
 *  through ClipCreator + Core::pushUndo, i.e. one undo step; undoing removes
 *  the bin clip, not the output file. add_to_bin=false skips the import.
 *
 *  Upscaling is GPU-heavy and slow (seconds per frame is normal), so start
 *  and dry_run always carry an estimate (frames, in/out dimensions, rough
 *  time range, temp-disk estimate) plus explicit time/GPU warnings; the
 *  estimate is a labelled heuristic, not a measurement. Frame counts and
 *  dimensions in results are integers; fps is the source rational. */
void registerAiUpscaleTools(ToolRegistry &registry);

} // namespace Mcp
