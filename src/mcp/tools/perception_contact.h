/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the Phase 5 perception read tools: contact_sheet (N sampled
 *  sequence frames composed into one grid image) and waveform (bucketed
 *  min/max/rms audio peaks for a clip span or the whole sequence, with an
 *  optional PNG rendering). Both are read-only and work in read-only
 *  permission mode. Images travel as base64 PNG in
 *  structuredContent.image {type:"image", data, mimeType} until the
 *  server lifts that shape into MCP image content blocks.
 *  Must be called on the GUI thread; handlers must be invoked there too. */
void registerContactWaveTools(ToolRegistry &registry);

} // namespace Mcp
