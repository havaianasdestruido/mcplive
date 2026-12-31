/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_detect` tool (Phase 15): scene / object / face
 *  detection as an async job. Actions: backends (detection report),
 *  start {kind: scenes|objects|faces, bin_id|path, backend?, model?,
 *  classes?, confidence?, sample_fps?, scene_threshold?} -> {job_id};
 *  status/result/cancel {job_id}. Backends: ffmpeg-scene (ffmpeg scene
 *  score -- the honest always-available base for cuts, not semantic
 *  scene understanding), yolo-onnx (ONNX Runtime in a Python venv;
 *  Ultralytics YOLO weights/code are AGPL-3.0, YOLOX is Apache-2.0 and
 *  preferred), mediapipe (face position only -- never identification,
 *  embeddings or attributes -- and object detection with a .tflite
 *  model). Results are integer frames at the project fps plus seconds;
 *  boxes are normalized 0..1 and grouped into positional tracks.
 *  When no backend for the requested kind is installed/configured,
 *  start fails with an honest no_backend error teaching how to install
 *  one; it never fabricates detections. Nothing in the project is
 *  mutated, so the tool is read-only. Handlers run on the GUI thread;
 *  the job itself is a QProcess chain (ffmpeg sample -> detector). */
void registerAiDetectTools(ToolRegistry &registry);

} // namespace Mcp
