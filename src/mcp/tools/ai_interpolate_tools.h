/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_interpolate` tool (Phase 15): frame interpolation
 *  (slow-motion / fps upconversion) as an async job. Actions:
 *  backends (detection report); start {bin_id|path, factor 2|4,
 *  backend?, model?, output_path?, overwrite?, add_to_bin?,
 *  allow_fallback?} -> {job_id}; status/result/cancel {job_id}.
 *
 *  Backends, in auto order: RIFE ncnn (rife-ncnn-vulkan + a model
 *  directory with flownet.param/bin), DAIN ncnn (dain-ncnn-vulkan),
 *  and -- declared as a non-AI fallback, never passed off as a neural
 *  model -- ffmpeg's minterpolate filter (classical motion-compensated
 *  interpolation), used only when allow_fallback is true (default) and
 *  reported with is_ai:false in every result. When no usable backend
 *  exists (or the requested one is missing, or allow_fallback is false
 *  and only ffmpeg is present), start fails with an honest no_backend
 *  error teaching how to install one; it never fabricates frames.
 *
 *  The target fps is exact rational arithmetic: source fps num/den
 *  (from ffprobe avg_frame_rate) times the factor, reduced; frame
 *  counts are integers ((source_frames - 1) * factor + 1, endpoints
 *  preserved, duration unchanged). Audio is stream-copied.
 *
 *  On completion the output file is ffprobe-validated and, when
 *  add_to_bin is true (default) and a project is open, imported as a
 *  NEW bin clip through ClipCreator::createClipFromFile inside one
 *  named undo step (runMutation), so the import is undoable; the
 *  original clip/file is never modified. Progress/cancel mirror into
 *  the generic JobRegistry (kind "ai_interpolate"), so the `jobs`
 *  tool sees and can cancel these jobs too. Handlers run on the GUI
 *  thread; the work itself is a QProcess chain (ffmpeg frame extract
 *  -> RIFE/DAIN -> ffmpeg encode, or a single ffmpeg minterpolate). */
void registerAiInterpolateTools(ToolRegistry &registry);

} // namespace Mcp
