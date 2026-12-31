/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_silence` tool (Phase 15): voice-activity silence
 *  detection as an async job, plus applying the cuts to the timeline.
 *
 *  Actions: backends (detection report); start {clip_id|bin_id|path,
 *  backend?, threshold?, noise_db?, min_silence_frames?,
 *  min_speech_frames?, padding_frames?, vad_aggressiveness?,
 *  model_path?} -> {job_id}; status/result/cancel {job_id};
 *  apply {job_id, clip_id?, padding_frames?, ripple_all_tracks?,
 *  dry_run?, expected_revision?, confirm_token?}.
 *
 *  Backends, in auto order: Silero VAD (the `silero_vad` Python package
 *  with torch, or onnxruntime plus a Silero .onnx model from
 *  model_path / MCPLIVE_SILERO_MODEL), WebRTC VAD (the `webrtcvad`
 *  Python module), and -- only when no VAD is installed, or when
 *  explicitly requested -- ffmpeg `silencedetect` as a declared
 *  fallback. The fallback is an energy threshold, NOT voice activity
 *  detection, and every result that used it says so (`fallback:true`
 *  plus a warning); it is never presented as VAD. Python candidates:
 *  MCPLIVE_AI_PYTHON, Kdenlive's speech venv, then python3/python on
 *  PATH. Nothing is downloaded and no model is fetched implicitly.
 *
 *  `threshold` (0..1, default 0.5) is the VAD speech probability
 *  limiar; `noise_db` (default -40) is the ffmpeg fallback limiar.
 *  `min_silence_frames` is the shortest silence worth reporting/
 *  cutting, `min_speech_frames` drops shorter speech blips, and
 *  `padding_frames` is the respiro kept on each side of every cut.
 *  Result ranges carry integer frames at the project fps: timeline
 *  frames when started from (or applied to) a clip, otherwise source
 *  frames relative to the file start.
 *
 *  apply reuses edit_workflow action remove_silences (looked up in
 *  the same ToolRegistry at call time) with the detected cut ranges
 *  as explicit silence_ranges, so the cut is ONE undo step with the
 *  framework's dry_run plan, expected_revision check, rollback and
 *  destructive confirm_token flow. Handlers run on the GUI thread;
 *  detection itself is a QProcess chain (ffmpeg extract -> VAD, or a
 *  single ffmpeg silencedetect) mirrored into JobRegistry. */
void registerAiSilenceTools(ToolRegistry &registry);

} // namespace Mcp
