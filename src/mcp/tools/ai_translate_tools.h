/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the `ai_translate` tool (Phase 15): automatic translation of
 *  subtitle cues / text segments as an async job, applicable as a new
 *  subtitle layer with one undo step.
 *
 *  Actions: backends (detection report); start {target_language,
 *  source_language?, backend?, model?, allow_cloud?, plus exactly one
 *  source: segments[{start_frame,end_frame,text}] | text
 *  (+start_frame/end_frame) | an existing subtitle layer
 *  (sequence_id?/source_layer, the default when no segments/text are
 *  given)} -> {job_id}; status/result/cancel {job_id}; apply {job_id,
 *  layer?, sequence_id?, style_name?, dry_run?, expected_revision?}
 *  writes the translated cues onto a (new) layer through runMutation.
 *
 *  Backends are local and really detected, never fabricated: Argos
 *  Translate (argospm/argos-translate on PATH, language packages
 *  pre-installed by the user), NLLB via Python/transformers with a
 *  local model directory (model argument or MCPLIVE_NLLB_MODEL; never
 *  downloaded implicitly), and a local LibreTranslate server
 *  (MCPLIVE_LIBRETRANSLATE_URL). A cloud LibreTranslate-compatible
 *  endpoint (MCPLIVE_TRANSLATE_CLOUD_URL) is used only when the caller
 *  passes backend:"cloud" AND allow_cloud:true; it is never
 *  autodetected. whisper-translate is reported for discoverability but
 *  is speech-to-English only, so it cannot translate subtitle text.
 *  With no backend, start fails with an honest no_backend error
 *  teaching how to install one. Handlers run on the GUI thread; the
 *  job itself is a QProcess (embedded Python worker) mirrored into
 *  JobRegistry with progress/cancel.
 *
 *  Integration note for the factory owner: add "ai_translate" to
 *  compoundTools in permissions.cpp so backends/status/result are
 *  allowed in read-only mode (start/apply stay mutations, like
 *  transcribe start / subtitles add). */
void registerAiTranslateTools(ToolRegistry &registry);

} // namespace Mcp
