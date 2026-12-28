/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the read-only preview_frame tool: renders one frame of a
 *  sequence (active by default) through MLT headless (KThumb::getFrame
 *  on the timeline producer, same path as MonitorProxy::extractFrame)
 *  and returns it as an MCP image. Args: frame (integer, default =
 *  playhead/producer position), sequence_id, max_width/max_height or
 *  scale, format png|jpeg, quality (jpeg). Works in read-only mode;
 *  never mutates the document (producer seek is restored). Must be
 *  called on the GUI thread; handlers must be invoked there too. */
void registerPreviewTools(ToolRegistry &registry);

} // namespace Mcp
