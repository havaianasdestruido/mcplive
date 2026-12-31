/*
    SPDX-FileCopyrightText: 2026 The MCPLive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// AgentOverlay — Fase 19 (modo agêntico ao vivo).
//
// Hosts one GhostCursor per connected agent (each with its own colour, per
// the Fase 20 multi-agent direction) plus a pulsing highlight around the
// clip/frame each agent is acting on. Purely visual: no MouseArea anywhere,
// so manual editing is never blocked.
//
// Coordinate contract
// -------------------
// All points/rects passed to this overlay are in *timeline content*
// coordinates: x = frame * timeScale, y = track Y inside the tracks area
// (the same space Clip.qml items live in). Two placements are supported:
//
//  1. Inside the scroll content (preferred): anchors.fill the content item,
//     leave scrollX/scrollY at 0. Cursors then scroll/zoom with the clips
//     for free, as long as timeScale stays bound to the timeline's.
//  2. Viewport-fixed sibling above the tracks: bind scrollX/scrollY to the
//     Flickable's contentX/contentY so content coords are shifted into
//     viewport coords.
//
// originX/originY cover overlays that span more than the tracks area
// (e.g. originX = trackHeaders.width, originY = ruler.height +
// subtitleTrack.height when the overlay covers the whole Timeline.qml).
//
// Integration sketch (Timeline.qml, inside scrollView.contentItem):
//     AgentOverlay {
//         id: agentOverlay
//         anchors.fill: parent
//         timeScale: root.timeScale
//         speedFactor: 1.0 // from the agentic-mode setting
//     }
//     // from the MCP live bridge, on each agent step:
//     agentOverlay.flyAgentToClip("bacon", "Bacon", clipRect, "cortando")
//     agentOverlay.flyAgentToFrame("bacon", "Bacon", frame, trackY, "seek")
//
// clipRect is {x, y, width, height} in content coordinates; the integrator
// resolves clipId -> rect (model start * timeScale, Logic.getTrackYFromId).

pragma ComponentBehavior: Bound

import QtQuick 2.15

Item {
    id: root

    // Pixels per frame; bind to Timeline.qml's root.timeScale.
    property real timeScale: 1.0
    // Shift applied to content coords (see header). 0 when over tracks only.
    property real originX: 0
    property real originY: 0
    // Scroll offset subtracted from content coords (viewport-fixed mode).
    property real scrollX: 0
    property real scrollY: 0
    // Master visibility (agentic mode on/off) and animation speed,
    // forwarded to every cursor. speedFactor <= 0 = instant.
    property bool agentsVisible: true
    property real speedFactor: 1.0
    property bool reducedMotion: false
    // How long the clip highlight stays after the cursor arrives (ms).
    property int highlightHoldMs: 1400

    readonly property int agentCount: agentsModel.count

    signal agentArrived(string agentId)
    signal agentPulseFinished(string agentId)

    // Distinct, colourblind-tolerant-ish palette for agents that do not
    // bring their own colour.
    readonly property var _palette: ["#e8590c", "#1971c2", "#2f9e44",
                                     "#9c36b5", "#e03131", "#0c8599",
                                     "#f08c00", "#5f3dc4"]
    property var _items: ({})   // agentId -> delegate item
    property var _pending: ({}) // agentId -> queued command (delegate not ready)

    // --- public API --------------------------------------------------------

    // Create the agent if needed (idempotent). colour may be "" to take the
    // next palette colour. Returns nothing; commands below also auto-create.
    function ensureAgent(agentId, agentName, colour) {
        if (root._indexOf(agentId) >= 0)
            return
        agentsModel.append({
            "agentId": agentId,
            "agentName": agentName !== undefined ? agentName : agentId,
            "agentColour": colour ? colour
                                  : root._palette[agentsModel.count % root._palette.length]
        })
    }

    function removeAgent(agentId) {
        var i = root._indexOf(agentId)
        if (i >= 0)
            agentsModel.remove(i)
        delete root._pending[agentId]
    }

    function clearAll() {
        agentsModel.clear()
        root._pending = ({})
    }

    // Fly to a raw content-space point.
    function flyAgentToPoint(agentId, agentName, px, py, labelText) {
        root.ensureAgent(agentId, agentName, "")
        root._dispatch(agentId, function (item) {
            item.flyTo(root._mapX(px), root._mapY(py), labelText, null)
        })
    }

    // Fly to a frame on a track. trackY/trackHeight are content-space
    // (Logic.getTrackYFromId + track height); the tip lands mid-track and a
    // vertical frame guide is shown at the target frame.
    function flyAgentToFrame(agentId, agentName, frame, trackY, trackHeight, labelText) {
        root.ensureAgent(agentId, agentName, "")
        var px = frame * root.timeScale
        var py = trackY + (trackHeight > 0 ? trackHeight / 2 : 0)
        root._dispatch(agentId, function (item) {
            item.flyTo(root._mapX(px), root._mapY(py), labelText,
                       { "frameX": root._mapX(px) })
        })
    }

    // Fly to a clip rect {x, y, width, height} in content coordinates and
    // highlight the clip. The tip lands near the clip's left edge (where a
    // cut/trim would happen), vertically centred.
    function flyAgentToClip(agentId, agentName, clipRect, labelText) {
        root.ensureAgent(agentId, agentName, "")
        var px = clipRect.x + Math.min(24, clipRect.width / 2)
        var py = clipRect.y + clipRect.height / 2
        root._dispatch(agentId, function (item) {
            item.flyTo(root._mapX(px), root._mapY(py), labelText, {
                "x": root._mapX(clipRect.x),
                "y": root._mapY(clipRect.y),
                "width": clipRect.width,
                "height": clipRect.height
            })
        })
    }

    function pulseAgent(agentId) {
        root._dispatch(agentId, function (item) { item.pulse() })
    }

    function setAgentLabel(agentId, labelText) {
        root._dispatch(agentId, function (item) { item.setLabel(labelText) })
    }

    function hideAgent(agentId) {
        root._dispatch(agentId, function (item) { item.hide() })
    }

    // --- internals ---------------------------------------------------------

    function _mapX(contentX) { return root.originX + contentX - root.scrollX }
    function _mapY(contentY) { return root.originY + contentY - root.scrollY }

    function _indexOf(agentId) {
        for (var i = 0; i < agentsModel.count; ++i) {
            if (agentsModel.get(i).agentId === agentId)
                return i
        }
        return -1
    }

    // Run cmd(delegate) now, or queue it until the delegate exists
    // (ListModel append + Repeater creation is not synchronous enough to
    // rely on in the same call stack as ensureAgent()).
    function _dispatch(agentId, cmd) {
        var item = root._items[agentId]
        if (item) {
            cmd(item)
        } else {
            root._pending[agentId] = cmd
        }
    }

    ListModel {
        id: agentsModel
    }

    Repeater {
        model: agentsModel

        delegate: Item {
            id: agentItem
            required property string agentId
            required property string agentName
            required property string agentColour

            anchors.fill: parent

            function flyTo(px, py, labelText, highlight) {
                if (highlight && highlight.width !== undefined) {
                    clipHighlight.x = highlight.x
                    clipHighlight.y = highlight.y
                    clipHighlight.width = highlight.width
                    clipHighlight.height = highlight.height
                    clipHighlight.visible = true
                    frameGuide.visible = false
                    highlightAnim.restart()
                } else if (highlight && highlight.frameX !== undefined) {
                    frameGuide.x = highlight.frameX
                    frameGuide.visible = true
                    clipHighlight.visible = false
                    highlightAnim.restart()
                } else {
                    highlightAnim.stop()
                    clipHighlight.opacity = 0
                    frameGuide.opacity = 0
                }
                ghost.flyTo(px, py, labelText)
            }
            function pulse() { ghost.pulse() }
            function setLabel(t) { ghost.setLabel(t) }
            function hide() { ghost.hide() }

            Component.onCompleted: {
                root._items[agentItem.agentId] = agentItem
                var cmd = root._pending[agentItem.agentId]
                if (cmd) {
                    delete root._pending[agentItem.agentId]
                    cmd(agentItem)
                }
            }
            Component.onDestruction: {
                if (root._items[agentItem.agentId] === agentItem)
                    delete root._items[agentItem.agentId]
            }

            // Highlight around the target clip.
            Rectangle {
                id: clipHighlight
                color: Qt.rgba(ghost.agentColor.r, ghost.agentColor.g,
                               ghost.agentColor.b, 0.14)
                border.width: 2
                border.color: ghost.agentColor
                radius: 3
                opacity: 0
            }

            // Vertical guide at the target frame.
            Rectangle {
                id: frameGuide
                y: 0
                width: 2
                height: parent.height
                color: ghost.agentColor
                opacity: 0
            }

            // Highlight lifecycle: fade in, hold, fade out. The border
            // "breathes" via opacity so it reads as alive, not selected.
            SequentialAnimation {
                id: highlightAnim
                ParallelAnimation {
                    NumberAnimation {
                        target: clipHighlight
                        property: "opacity"
                        from: 0
                        to: 1
                        duration: 180
                    }
                    NumberAnimation {
                        target: frameGuide
                        property: "opacity"
                        from: 0
                        to: 0.8
                        duration: 180
                    }
                }
                PauseAnimation { duration: root.highlightHoldMs }
                ParallelAnimation {
                    NumberAnimation {
                        target: clipHighlight
                        property: "opacity"
                        to: 0
                        duration: 450
                    }
                    NumberAnimation {
                        target: frameGuide
                        property: "opacity"
                        to: 0
                        duration: 450
                    }
                }
            }

            GhostCursor {
                id: ghost
                agentName: agentItem.agentName
                agentColor: agentItem.agentColour
                active: root.agentsVisible
                speedFactor: root.speedFactor
                reducedMotion: root.reducedMotion
                onArrived: root.agentArrived(agentItem.agentId)
                onPulseFinished: root.agentPulseFinished(agentItem.agentId)
            }
        }
    }
}
