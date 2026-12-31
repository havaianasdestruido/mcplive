/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_voice` tool (Phase 15): text-to-speech / dubbing as
 *  an async job. Actions: backends (detection report), voices
 *  {backend?, language?}, start {text|segments, backend?, voice?,
 *  language?, speed?, destination?, ...} -> {job_id}, status {job_id},
 *  result {job_id}, cancel {job_id}.
 *
 *  Local backends are detected for real (PATH + voice/model files on
 *  disk, espeak-ng --voices): Piper (--model voice.onnx, text on
 *  stdin), espeak-ng (-v voice, text on stdin) and Coqui TTS (`tts`
 *  CLI). Autodetect never leaves the machine (piper -> coqui ->
 *  espeak-ng); with no usable local backend, start fails with an
 *  honest no_backend error teaching how to install one and never
 *  fabricates audio. A cloud backend exists only as explicit opt-in:
 *  backend="cloud" plus allow_cloud=true per call plus a user
 *  configured MCPLIVE_TTS_CLOUD_ENDPOINT / MCPLIVE_TTS_CLOUD_API_KEY
 *  environment (OpenAI-compatible speech endpoint); the agent cannot
 *  supply the endpoint or the key, and reference audio is never
 *  uploaded.
 *
 *  Voice cloning (reference_audio_path, Coqui XTTS locally) requires
 *  explicit consent in the same call: voice_cloning_consent=true and a
 *  non-empty consent_statement naming the rights basis; without both,
 *  nothing runs.
 *
 *  Dubbing: segments[{text, start_frame?}] synthesizes each line and
 *  mixes them at integer timeline frames (all-or-none start_frame;
 *  omitted means back-to-back). Output is a .wav file; destination
 *  "bin" (default) imports it into the project bin, "clip" also
 *  inserts it on an audio track at frame/append, "file" only writes
 *  the file. Bin/clip application happens on job completion on the
 *  GUI thread as ONE named undo step through runMutation, after
 *  re-checking permission, project identity and expected_revision;
 *  if application fails the .wav is kept and the error says so.
 *  Handlers run on the GUI thread; synthesis is a QProcess chain
 *  (backend per segment -> ffmpeg mix/normalize) mirrored into
 *  JobRegistry under kind "ai_voice". */
void registerAiVoiceTools(ToolRegistry &registry);

} // namespace Mcp
