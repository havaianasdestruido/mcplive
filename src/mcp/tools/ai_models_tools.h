/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonArray>
#include <QString>

namespace Mcp {

class ToolRegistry;

/** Register the `ai_models` tool (Phase 15): the model catalog core
 *  shared by every ai_* capability tool (ai_translate, ai_voice,
 *  ai_matting, ai_upscale, ai_stabilize, ai_detect, ai_silence,
 *  ai_separate, ai_denoise, ai_colorize, ai_interpolate, ai_generate,
 *  ai_search; transcription stays in the Phase 6 `transcribe` tool).
 *
 *  Actions:
 *  - catalog {capability?, local_only?}: every known model with id,
 *    capability, approximate size, license, minimum hardware,
 *    local/cloud, backend and installed state. Local first; cloud
 *    entries are opt-in only and carry a cost note + the API-key
 *    environment variable they need. Nothing is ever sent to a cloud
 *    service by this tool.
 *  - list {capability?}: only models actually present on disk (the
 *    mcplive models root, plus legacy Kdenlive Whisper/Vosk/SAM2
 *    folders reported as legacy installs).
 *  - status {model_id?}: one model in detail, or a summary (counts,
 *    disk usage, models root) when model_id is omitted.
 *  - download {model_id, allow_cloud?}: async JobRegistry job
 *    (kind "ai-model-download", poll/cancel via the jobs tool).
 *    Honest by construction: entries without a verified direct
 *    download URL fail the job with download_unavailable and manual
 *    install instructions instead of pretending (the Phase 14
 *    downloader, when it lands, is expected to fill those in);
 *    cloud entries are refused unless allow_cloud is explicitly
 *    true, and even then there is nothing to download locally.
 *  - remove {model_id}: delete a downloaded model from the mcplive
 *    models root. Destructive (confirm_token flow via permissions);
 *    legacy Kdenlive installs are never touched.
 *
 *  Models root: $MCPLIVE_AI_MODELS_DIR, else
 *  <AppLocalDataLocation>/mcplive-ai-models, one subdirectory per
 *  model id. Handlers run on the GUI thread; downloads are
 *  QNetworkAccessManager replies reporting into JobRegistry. */
void registerAiModelTools(ToolRegistry &registry);

/** Catalog as JSON (same entries the catalog action returns, without
 *  installed-state probing). For sibling ai_* tools that need to
 *  validate a model_id or describe their backend choices. */
QJsonArray aiModelCatalog();

/** Absolute path of the mcplive AI models root (not created). */
QString aiModelsRootDir();

/** True when @p modelId is present under the models root; when
 *  @p pathOut is given it receives the model directory/file path.
 *  Legacy Kdenlive installs do not count here. */
bool aiModelInstalled(const QString &modelId, QString *pathOut = nullptr);

} // namespace Mcp
