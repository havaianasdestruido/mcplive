/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

namespace Mcp
{

class ToolRegistry;

/**
 * Register the read-only media tools: `media_probe`, `effects_catalog`,
 * `render` (action "presets") and `history` (action "list").
 *
 * All four are pure reads: they never mutate the project, never push undo
 * commands and never mark the document modified. They must be called on
 * the main (GUI) thread, like every other MCP tool handler, because they
 * touch Core singletons (EffectsRepository, RenderPresetRepository, the
 * document undo stack) and create a throwaway MLT producer for probing.
 */
void registerMediaReadTools(ToolRegistry &registry);

} // namespace Mcp
