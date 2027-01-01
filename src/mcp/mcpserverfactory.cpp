/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "mcp/mcpserverfactory.h"

#include "core.h"
#include "doc/kdenlivedoc.h"
#include "mcp/ids.h"
#include "mcp/mcpserver.h"
#include "mcp/tools/readtools_media.h"
#include "mcp/tools/readtools_project.h"
#include "mcp/tools/readtools_timeline.h"
#include "mcp/tools/toolregistry.h"
#include "mcp/tools/writetools_bin.h"
#include "mcp/tools/writetools_clips.h"
#include "mcp/tools/writetools_media.h"
#include "mcp/tools/writetools_audio.h"
#include "mcp/tools/writetools_subtitles.h"
#include "mcp/tools/writetools_titles.h"
#include "mcp/tools/writetools_keyframes.h"
#include "mcp/tools/writetools_transitions.h"
#include "mcp/tools/writetools_effects.h"
#include "mcp/tools/writetools_project.h"
#include "mcp/tools/writetools_tracks.h"
#include "mcp/tools/perception_preview.h"
#include "mcp/tools/perception_contact.h"
#include "mcp/tools/perception_qc.h"
#include "mcp/tools/perception_monitor.h"
#include "mcp/tools/analyze_tools.h"
#include "mcp/tools/workflow_tools.h"
#include "mcp/tools/render_tools.h"
#include "mcp/tools/jobs_tools.h"
#include "mcp/tools/media_online_tools.h"
#include "mcp/tools/interchange_export.h"
#include "mcp/tools/models_tools.h"
#include "mcp/tools/transcribe_tools.h"
#include "mcp/tools/render_validate.h"
#include "mcp/tools/scripttools.h"
#include "mcp/tools/artcraft_tools.h"
#include "mcp/tools/agentic_tools.h"
#include "mcp/tools/ai_models_tools.h"
#include "mcp/tools/ai_translate_tools.h"
#include "mcp/tools/ai_voice_tools.h"
#include "mcp/tools/ai_matting_tools.h"
#include "mcp/tools/ai_upscale_tools.h"
#include "mcp/tools/ai_stabilize_tools.h"
#include "mcp/tools/ai_detect_tools.h"
#include "mcp/tools/ai_silence_tools.h"
#include "mcp/tools/ai_separate_tools.h"
#include "mcp/tools/ai_denoise_tools.h"
#include "mcp/tools/ai_colorize_tools.h"
#include "mcp/tools/ai_interpolate_tools.h"
#include "mcp/tools/ai_generate_tools.h"
#include "mcp/tools/ai_search_tools.h"

#include <config-kdenlive.h>

#include <QJsonObject>

namespace Mcp {

std::unique_ptr<Server> makeMcpServer(const QString &mode, std::function<int()> clientCount)
{
    auto server = std::make_unique<Server>();
    server->setAppStatusProvider([mode, clientCount]() {
        QJsonObject status;
        status.insert(QStringLiteral("version"), QStringLiteral(KDENLIVE_VERSION));
        status.insert(QStringLiteral("mode"), mode);
        status.insert(QStringLiteral("clients"), clientCount ? clientCount() : 1);
        status.insert(QStringLiteral("revision"), static_cast<qint64>(currentRevision()));
        KdenliveDoc *doc = pCore ? pCore->currentDoc() : nullptr;
        status.insert(QStringLiteral("projectOpen"), doc != nullptr);
        status.insert(QStringLiteral("projectPath"), doc ? doc->url().toLocalFile() : QString());
        return status;
    });
    registerProjectReadTools(server->registry());
    registerTimelineReadTools(server->registry());
    registerMediaReadTools(server->registry());
    // Write tools after read tools: they supersede project/sequences/
    // history definitions with read+write supersets.
    registerProjectWriteTools(server->registry());
    registerBinWriteTools(server->registry());
    registerTrackWriteTools(server->registry());
    registerClipWriteTools(server->registry());
    registerEffectsWriteTools(server->registry());
    registerTransitionsWriteTools(server->registry());
    registerKeyframesWriteTools(server->registry());
    registerTitlesWriteTools(server->registry());
    registerSubtitlesWriteTools(server->registry());
    registerAudioWriteTools(server->registry());
    registerMediaWriteTools(server->registry());
    registerPreviewTools(server->registry());
    {
        ResourceTemplateDef frameTemplate;
        frameTemplate.uriTemplate = frameResourceUriTemplate();
        frameTemplate.definition = frameResourceTemplateDefinition();
        frameTemplate.matches = [](const QString &uri) { return isFrameResourceUri(uri); };
        frameTemplate.read = [](const QString &uri) { return readFrameResource(uri); };
        server->registry().addResourceTemplate(frameTemplate);
    }
    registerContactWaveTools(server->registry());
    registerQcTools(server->registry());
    registerMonitorTools(server->registry());
    registerAnalyzeTools(server->registry());
    registerWorkflowTools(server->registry());
    registerRenderTools(server->registry());
    registerJobsTools(server->registry());
    registerInterchangeExportTools(server->registry()); // merged export+import dispatch
    registerTranscribeTools(server->registry());
    registerModelsTools(server->registry());
    registerRenderValidateTools(server->registry());
    registerScriptTools(server->registry());
    registerOnlineMediaTools(server->registry()); // Fase 17 media_search/media_download
    registerAiModelTools(server->registry());
    registerAiTranslateTools(server->registry());
    registerAiVoiceTools(server->registry());
    registerAiMattingTools(server->registry());
    registerAiUpscaleTools(server->registry());
    registerAiStabilizeTools(server->registry());
    registerAiDetectTools(server->registry());
    registerAiSilenceTools(server->registry());
    registerAiSeparateTools(server->registry());
    registerAiDenoiseTools(server->registry());
    registerAiColorizeTools(server->registry());
    registerAiInterpolateTools(server->registry());
    registerAiGenerateTools(server->registry());
    registerAiSearchTools(server->registry());
    registerArtCraftTools(server->registry()); // Fase 27 ArtCraft MCP proxy
    registerAgenticTools(server->registry()); // Fase 19 live agentic mode (last: tools/list pagination)
    return server;
}

} // namespace Mcp
