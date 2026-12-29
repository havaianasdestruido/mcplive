/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

#include <QJsonObject>
#include <QString>

namespace Mcp {

class ToolRegistry;
struct ToolResult;

/** Register the read-only preview_frame tool: renders one frame of a
 *  sequence (active by default) through MLT headless (KThumb::getFrame
 *  on the timeline producer, same path as MonitorProxy::extractFrame)
 *  and returns it as an MCP image. Args: frame (integer, default =
 *  playhead/producer position), sequence_id, max_width/max_height or
 *  scale, format png|jpeg, quality (jpeg). Works in read-only mode;
 *  never mutates the document (producer seek is restored). Must be
 *  called on the GUI thread; handlers must be invoked there too. */
void registerPreviewTools(ToolRegistry &registry);

/** Frame resource template (Phase 7 follow-up):
 *  `kdenlive://frame/{sequence}/{frame}` where {sequence} is a
 *  sequence UUID (with or without the `sequence:` prefix, or the
 *  literal `active`) and {frame} an integer timeline frame. Optional
 *  query: ?max_width=&max_height=&format=png|jpeg&quality=.
 *  The registry/server do not support templated resources or blob
 *  contents yet; the exact hooks are listed in the Phase 7 REPORT.
 *  These three functions are the whole implementation side. */
QString frameResourceUriTemplate();
QJsonObject frameResourceTemplateDefinition();
bool isFrameResourceUri(const QString &uri);
/** Render the frame named by uri. On success structuredContent is
 *  {uri, mimeType, blob (base64), sequence_id, frame, width, height,
 *  duration_frames} — shaped for resources/read contents[] once the
 *  server emits blob instead of text for image mime types. Errors
 *  teach the valid URI shape / frame range (same renderer and
 *  read-only guarantees as preview_frame). */
ToolResult readFrameResource(const QString &uri);

} // namespace Mcp
