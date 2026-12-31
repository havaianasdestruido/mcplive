/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_denoise` tool (Phase 15): speech noise suppression
 *  as an async job, modelled on `transcribe`. Actions: backends
 *  (detection report); start {bin_id|path, backend?, strength?, mix?,
 *  model?, output_path?, add_to_bin?, dry_run?} -> {job_id};
 *  status/result/cancel {job_id}.
 *
 *  Backends, in auto order: DeepFilterNet (`deep-filter` Rust CLI or
 *  `deepFilter` Python CLI, 48 kHz WAV), RNNoise (`rnnoise_demo` raw
 *  48 kHz mono PCM, or ffmpeg `arnndn` with a .rnnn model), and the
 *  declared non-AI fallback ffmpeg `afftdn` (FFT spectral subtraction).
 *  The fallback is never passed off as AI: backends/start/result all
 *  carry is_ai + fallback_used, and forcing an unavailable backend
 *  fails with an honest no_backend error instead of substituting.
 *
 *  strength (0..1) maps to each backend's native aggressiveness
 *  (DeepFilterNet attenuation limit, afftdn nr/nf, arnndn mix; the
 *  rnnoise_demo binary has no knob, so there strength scales the wet
 *  mix and says so). mix (0..1) is the wet proportion in a final
 *  dry/wet blend. The denoised 48 kHz WAV is written next to the
 *  source (never overwriting) or to output_path, and by default added
 *  to the bin as a NEW clip in one undo step; the source clip/file is
 *  never modified. Result frames are integers at the project fps.
 *  Handlers run on the GUI thread; the job is a QProcess chain
 *  (ffprobe -> ffmpeg extract -> denoiser -> ffmpeg mix/finalize)
 *  mirrored into JobRegistry like render/transcribe. */
void registerAiDenoiseTools(ToolRegistry &registry);

} // namespace Mcp
