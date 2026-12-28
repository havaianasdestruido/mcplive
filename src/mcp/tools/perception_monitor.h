/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#pragma once

namespace Mcp {

class ToolRegistry;

/** Register the monitor tool (PLAN.md §6.6): playhead/selection
 *  get/set plus playback play/pause, so a human can follow along.
 *
 *  Playhead and selection are view/document state, not project
 *  content: set_playhead/set_selection create NO undo step, do not
 *  mark the document modified, and are allowed in read-only
 *  permission mode (they cannot alter the project). get is read-only.
 *  Headless there is no consumer: playhead is kept as document state
 *  per sequence, selection lives in the timeline model, and
 *  play/pause return an honest error instead of pretending.
 *  Must be called on the GUI thread. */
void registerMonitorTools(ToolRegistry &registry);

} // namespace Mcp
