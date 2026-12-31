/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_generate` tool (Phase 15): AI image/video generation
 *  as an async job. Actions: backends (detection report); start
 *  {prompt, negative_prompt?, kind? image|video, backend?, model?,
 *  width?, height?, seed?, steps?, cfg_scale?, sampler?, quality?,
 *  output_path?, folder_id?, add_to_bin?, overwrite?, workflow_path?,
 *  allow_cloud?, max_cost_usd?, confirm_token?, dry_run?,
 *  timeout_seconds?} -> {job_id}; status/result/cancel {job_id}.
 *
 *  Local backends, detected by probing (never assumed): ComfyUI
 *  (MCPLIVE_COMFYUI_URL, default http://127.0.0.1:8188; built-in
 *  txt2img workflow, or a user-supplied API-format workflow_path with
 *  {{prompt}}/{{negative_prompt}}/{{width}}/{{height}}/{{seed}}/
 *  {{model}} placeholders, which is also the video path),
 *  AUTOMATIC1111 (MCPLIVE_A1111_URL, default http://127.0.0.1:7860,
 *  needs --api), stable-diffusion.cpp CLI (sd-cli/sd on PATH plus a
 *  model file). Cloud (OpenAI images) is never auto-selected and needs
 *  three gates: operator opt-in MCPLIVE_AI_CLOUD_OPT_IN=1 plus an API
 *  key in MCPLIVE_OPENAI_API_KEY/OPENAI_API_KEY (environment only,
 *  never a tool argument, never logged/reported), per-call
 *  allow_cloud:true with a max_cost_usd cap covering the estimate, and
 *  a single-use confirm_token issued against the exact request and
 *  its cost estimate. A non-loopback local-backend URL (operator-set
 *  via env) is treated as remote and goes through the same
 *  confirmation. With no backend available, start fails with an
 *  honest no_backend error teaching how to install/enable one; it
 *  never fabricates media.
 *
 *  The result file is written inside the allowed write roots, a
 *  sidecar "<file>.ai.json" records origin metadata (backend, model,
 *  prompt, seed, size; never any key), and by default the clip is
 *  imported into the bin as one undoable step (runMutation macro +
 *  ClipCreator undo/redo) with the same metadata stamped as the
 *  "kdenlive:ai_generated" producer property. Handlers and job
 *  callbacks run on the GUI thread; work is QNetworkReply/QProcess
 *  driven and mirrored into JobRegistry (kind "ai_generate"), so
 *  `jobs cancel` works too. */
void registerAiGenerateTools(ToolRegistry &registry);

} // namespace Mcp
