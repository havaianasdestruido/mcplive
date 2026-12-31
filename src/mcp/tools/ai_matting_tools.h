/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_matting` tool (Phase 15): AI background removal /
 *  matting as an async job. Actions: backends; start {bin_id|path,
 *  output_path?, backend?, model?, edge_mode?, alpha_threshold?,
 *  feather_px?, start_frame?, end_frame?, output_format?, keep_audio?,
 *  add_to_bin?, overwrite?} -> {job_id}; status/result/cancel {job_id}.
 *
 *  Backends, in autodetect order: rembg CLI on PATH (always invoked
 *  with an explicit `-m <model>`; our default is u2net because rembg's
 *  own default, bria-rmbg / RMBG-2.0, is under a BRIA licence that
 *  requires a paid agreement for commercial use -- bria-rmbg is only
 *  ever used when the caller names it explicitly, and then the result
 *  carries a license_warning), MODNet ONNX and RobustVideoMatting
 *  (RVM) ONNX via a Python interpreter with onnxruntime+Pillow+numpy
 *  (model path from "model" or MCPLIVE_MODNET_ONNX / MCPLIVE_RVM_ONNX,
 *  interpreter from MCPLIVE_AI_PYTHON or python3). RVM is recurrent:
 *  frames are matted in order with state carried across the sequence,
 *  which is the temporally stable choice for video; MODNet/rembg matte
 *  each frame independently.
 *
 *  Pipeline (QProcess chain on the GUI thread, mirroring transcribe):
 *  ffmpeg extracts the [start_frame, end_frame) integer-frame range as
 *  PNGs, the backend writes RGBA PNGs, optional alpha threshold /
 *  feather post-processing runs, ffmpeg encodes an alpha video
 *  (mov ProRes 4444 by default, mkv FFV1 lossless, or webm VP9 --
 *  whose alpha some decoders ignore; png for stills), and the
 *  result is imported into the bin as ONE undo step (add_to_bin,
 *  default true; undo removes the bin clip, the file stays). The
 *  output file only appears at output_path on success. When no
 *  backend is installed, start fails with an honest no_backend error
 *  teaching how to install one; it never fabricates a matte. */
void registerAiMattingTools(ToolRegistry &registry);

} // namespace Mcp
