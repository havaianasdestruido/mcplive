/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include "mcp/tools/toolregistry.h"

namespace Mcp {

/** @brief Register media relink/proxy write tools (Phase 4, A7).
 *
 * Tools:
 *  - `media_relink`: point a bin clip at a new file (bin_id + path),
 *    find it by file name inside a folder (bin_id + search_folder), or
 *    relink every missing clip by file name (all_missing +
 *    search_folder, recursive by default). Ambiguous matches are
 *    reported, never guessed.
 *  - `media_proxy`: action status|enable|disable for one clip
 *    (bin_id) or all proxy-capable clips (all=true). Enable requests
 *    proxy generation through the same property the GUI sets
 *    (kdenlive:proxy), so the upstream ProxyTask builds the file;
 *    status reports has_proxy/proxy_path per clip.
 *
 * Every mutation runs through runMutation() (one named undo step,
 * dry_run, expected_revision, permission gate) and every path is
 * checked against the allowed roots. Neither tool is destructive:
 * relink keeps the old path in the undo step, proxy disable only
 * detaches the proxy (the file stays in the cache).
 *
 * Handlers must be called on the GUI/main thread.
 */
void registerMediaWriteTools(ToolRegistry &registry);

} // namespace Mcp
