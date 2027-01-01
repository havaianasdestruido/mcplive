# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Native MCP (Model Context Protocol) server. Only included when BUILD_MCP
# is ON (see src/CMakeLists.txt). Sources are appended to kdenlive_SRCS in
# the parent scope, following the pattern of the other src/ subdirectories.
# The Qt Network link for the HTTP transport lives in src/CMakeLists.txt,
# next to the other kdenliveLib link libraries.

list(APPEND kdenlive_SRCS
    mcp/mcpserver.cpp
    mcp/protocol/protocol.cpp
    mcp/mcpheadless.cpp
    mcp/mcpserverfactory.cpp
    mcp/mcpgui.cpp
    mcp/notifications.cpp
    mcp/mcpbridge.cpp
    mcp/discovery.cpp
    mcp/transport/localsockettransport.cpp
    mcp/transport/stdiotransport.cpp
    mcp/transport/mcplog.cpp
    mcp/transport/httptransport.cpp
    mcp/session/idregistry.cpp
    mcp/tools/toolregistry.cpp
    mcp/tools/readtools_project.cpp
    mcp/tools/readtools_timeline.cpp
    mcp/tools/readtools_media.cpp
    mcp/ids.cpp
    mcp/permissions.cpp
    mcp/transaction.cpp
    mcp/tools/writetools_project.cpp
    mcp/tools/writetools_bin.cpp
    mcp/tools/writetools_tracks.cpp
    mcp/tools/writetools_clips.cpp
    mcp/tools/writetools_media.cpp
    mcp/tools/writetools_audio.cpp
    mcp/tools/writetools_subtitles.cpp
    mcp/tools/writetools_titles.cpp
    mcp/tools/writetools_keyframes.cpp
    mcp/tools/writetools_transitions.cpp
    mcp/tools/writetools_effects.cpp
    mcp/tools/perception_preview.cpp
    mcp/tools/perception_contact.cpp
    mcp/tools/perception_qc.cpp
    mcp/tools/perception_monitor.cpp
    mcp/tools/analyze_tools.cpp
    mcp/tools/workflow_tools.cpp
    mcp/prompts.cpp
    mcp/jobs.cpp
    mcp/tasks.cpp
    mcp/tools/render_tools.cpp
    mcp/tools/jobs_tools.cpp
    mcp/tools/interchange_export.cpp
    mcp/tools/interchange_import.cpp
    mcp/tools/transcribe_tools.cpp
    mcp/tools/models_tools.cpp
    mcp/tools/render_validate.cpp
    mcp/tools/scripttools.cpp
    mcp/agenticevents.cpp
    mcp/agentichighlight.cpp
    mcp/agenticpanel.cpp
    mcp/agenticgate.cpp
    mcp/agenticpacing.cpp
    mcp/agenticaudit.cpp
    mcp/agenticundo.cpp
    mcp/agenticidentity.cpp
    mcp/agenticfollow.cpp
    mcp/agenticsettings.cpp
    mcp/agenticconflict.cpp
    mcp/tools/media_online_tools.cpp
    mcp/tools/ai_models_tools.cpp
    mcp/tools/ai_translate_tools.cpp
    mcp/tools/ai_voice_tools.cpp
    mcp/tools/ai_matting_tools.cpp
    mcp/tools/ai_upscale_tools.cpp
    mcp/tools/ai_stabilize_tools.cpp
    mcp/tools/ai_detect_tools.cpp
    mcp/tools/ai_silence_tools.cpp
    mcp/tools/ai_separate_tools.cpp
    mcp/tools/ai_denoise_tools.cpp
    mcp/tools/ai_colorize_tools.cpp
    mcp/tools/ai_interpolate_tools.cpp
    mcp/tools/ai_generate_tools.cpp
    mcp/tools/ai_search_tools.cpp
    mcp/tools/artcraft_tools.cpp
    mcp/tools/agentic_tools.cpp
)

set(kdenlive_SRCS ${kdenlive_SRCS} PARENT_SCOPE)
