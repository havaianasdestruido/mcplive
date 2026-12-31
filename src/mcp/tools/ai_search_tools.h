/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_search` tool (Phase 15): semantic search over the
 *  project bin with a LOCAL CLIP/SigLIP embedding backend. Actions:
 *  backends (detection report), index (async JobRegistry job: sample
 *  frames with ffmpeg, embed them, cache the index on disk keyed by
 *  the SHA-256 of the source file), status {job_id?}, query {text} ->
 *  clips/frames ranked by cosine score (integer frames at the project
 *  fps), cancel {job_id}.
 *
 *  Backends, all local, nothing is ever downloaded: an external
 *  embedder executable (MCPLIVE_AI_SEARCH_EMBEDDER, or siglip-embed /
 *  clip-embed / open-clip-embed on PATH) speaking JSON lines on
 *  stdin/stdout, Python open_clip with a local checkpoint file
 *  (MCPLIVE_AI_SEARCH_CHECKPOINT), or Python transformers SigLIP from
 *  a local model directory (MCPLIVE_AI_SEARCH_SIGLIP_DIR,
 *  local_files_only). When no backend is available or nothing in
 *  scope is indexed, query falls back to a DECLARED filename/tag
 *  token search (mode "filename_fallback", semantic:false) unless
 *  allow_fallback=false; it never presents name matches as semantic
 *  scores. Indexing mutates nothing in the project (cache files only).
 *  Handlers run on the GUI thread; the index job runs on a worker
 *  thread and reports through JobRegistry (kind "ai_search_index"). */
void registerAiSearchTools(ToolRegistry &registry);

} // namespace Mcp
