// SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#pragma once
namespace Mcp {
class ToolRegistry;
/** Phase 27: ArtCraft proxy tools. `artcraft` compound tool:
 *  apps {} -> installed suite apps + CLI paths; tools {app} -> that app's
 *  MCP tools (proxied names artcraft.<app>.<tool>); call {app, tool,
 *  arguments} -> forwards to `<app>-cli mcp`. Missing app = actionable
 *  error, never a fake success. */
void registerArtCraftTools(ToolRegistry &registry);
} // namespace Mcp
