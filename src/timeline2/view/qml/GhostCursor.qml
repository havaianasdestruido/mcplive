/*
    SPDX-FileCopyrightText: 2026 The MCPLive contributors

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

// GhostCursor — Fase 19 (modo agêntico ao vivo).
//
// A single agent's "ghost" pointer that flies over the timeline to the
// clip/frame the agent is about to touch, pulses on arrival and carries a
// name/action label chip. Purely visual: it contains no MouseArea and never
// intercepts input, so the human can keep editing while it moves.
//
// Coordinate contract: the item's (x, y) is the cursor tip, in the parent's
// coordinate space. AgentOverlay.qml converts frames/track positions into
// that space; standalone users can call flyTo() with raw pixels.
//
// Typical use:
//     GhostCursor {
//         id: ghost
//         agentName: "Bacon"
//         agentColor: "#e8590c"
//         onArrived: doTheEdit()
//     }
//     ghost.flyTo(clipX + 12, trackY + trackHeight / 2, "cortando clipe")

pragma ComponentBehavior: Bound

import QtQuick 2.15

Item {
    id: root

    // --- identity / label -------------------------------------------------
    property string agentName: ""
    // Current action text, e.g. "movendo clipe". Empty shows only the name.
    property string label: ""
    property color agentColor: "#e8590c"
    property bool showLabel: true
    // Flip the chip to the left of the tip (near the right edge).
    property bool labelOnLeft: false

    // --- behaviour ---------------------------------------------------------
    // Master switch. Turning it off fades the cursor out; turning it on
    // fades it back in at its current position.
    property bool active: true
    // Animation speed multiplier (Fase 19: tempo real / acelerado /
    // instantâneo). 1 = normal, 2 = twice as fast, <= 0 = instant teleport
    // (still pulses, so the user sees where the agent acted).
    property real speedFactor: 1.0
    // Respect reduced-motion: no flight, no idle bobbing, pulse only.
    property bool reducedMotion: false
    // Pulse automatically when a flight finishes.
    property bool pulseOnArrive: true
    // Subtle idle bobbing while parked at a target.
    property bool idleBobbing: true

    readonly property bool flying: travelAnim.running
    readonly property bool hasPosition: _hasPosition
    // hide() sets this instead of touching `active`, so an external binding
    // on `active` (e.g. AgentOverlay.agentsVisible) is never broken.
    property bool _dismissed: false
    readonly property bool _effectiveActive: active && !_dismissed
    property bool _suppressArrived: false
    property bool _hasPosition: false
    property real _targetX: 0
    property real _targetY: 0

    signal arrived()
    signal pulseFinished()

    width: 0
    height: 0
    opacity: 0
    visible: false
    z: 1000

    Accessible.role: Accessible.StaticText
    Accessible.name: agentName.length > 0
                     ? (label.length > 0 ? agentName + ": " + label : agentName)
                     : label

    // --- public API --------------------------------------------------------

    // Teleport to (px, py) without flying. Used for first appearance.
    function placeAt(px, py) {
        root._suppressArrived = true
        travelAnim.stop()
        root._suppressArrived = false
        root.x = px
        root.y = py
        root._targetX = px
        root._targetY = py
        root._hasPosition = true
        root._syncLabelSide()
    }

    // Fly to (px, py), optionally updating the action label. Emits arrived()
    // when the flight (or teleport) completes. First ever call teleports,
    // so the cursor never sweeps in from the (0,0) corner.
    function flyTo(px, py, labelText) {
        root._dismissed = false
        if (labelText !== undefined)
            root.label = labelText
        if (!root._hasPosition) {
            root.placeAt(px, py)
            root._show()
            if (root.pulseOnArrive)
                root.pulse()
            Qt.callLater(root.arrived)
            return
        }
        root._targetX = px
        root._targetY = py
        root._syncLabelSide()
        root._show()
        if (root.reducedMotion || root.speedFactor <= 0) {
            root.placeAt(px, py)
            if (root.pulseOnArrive)
                root.pulse()
            Qt.callLater(root.arrived)
            return
        }
        var dx = px - root.x
        var dy = py - root.y
        var dist = Math.sqrt(dx * dx + dy * dy)
        if (dist < 2) {
            root.placeAt(px, py)
            if (root.pulseOnArrive)
                root.pulse()
            Qt.callLater(root.arrived)
            return
        }
        // Distance-based duration: short hops stay snappy, long flights
        // across the timeline do not drag. ~0.45 ms/px, clamped.
        var duration = Math.max(180, Math.min(900, dist * 0.45)) / root.speedFactor
        xAnim.from = root.x
        xAnim.to = px
        xAnim.duration = duration
        yAnim.from = root.y
        yAnim.to = py
        yAnim.duration = duration
        // Lean into the direction of travel, like a real pointer flick.
        leanAnim.to = Math.max(-18, Math.min(18, dx * 0.04))
        leanAnim.duration = duration * 0.5
        root._suppressArrived = true
        travelAnim.restart()
        root._suppressArrived = false
    }

    // Expanding ring at the tip: "the agent acted here".
    function pulse() {
        pulseAnim.restart()
    }

    function setLabel(labelText) {
        root.label = labelText
    }

    function hide() {
        root._dismissed = true
    }

    function show() {
        root._dismissed = false
        root._show()
    }

    // --- internals ---------------------------------------------------------

    function _show() {
        if (!root._effectiveActive)
            return
        root.visible = true
        fadeAnim.to = 1
        fadeAnim.restart()
    }

    function _syncLabelSide() {
        if (parent && parent.width > 0)
            root.labelOnLeft = root._targetX > parent.width - 240
    }

    on_EffectiveActiveChanged: {
        if (root._effectiveActive) {
            if (root._hasPosition)
                root._show()
        } else {
            root._suppressArrived = true
            travelAnim.stop()
            root._suppressArrived = false
            fadeAnim.to = 0
            fadeAnim.restart()
        }
    }

    NumberAnimation {
        id: fadeAnim
        target: root
        property: "opacity"
        duration: 160
        easing.type: Easing.OutQuad
        onStopped: {
            if (root.opacity <= 0.01 && !root._effectiveActive)
                root.visible = false
        }
    }

    ParallelAnimation {
        id: travelAnim
        NumberAnimation {
            id: xAnim
            target: root
            property: "x"
            easing.type: Easing.InOutCubic
        }
        NumberAnimation {
            id: yAnim
            target: root
            property: "y"
            // Slightly different curve than x gives the flight a gentle arc
            // instead of a dead-straight slide.
            easing.type: Easing.InOutQuad
        }
        SequentialAnimation {
            NumberAnimation {
                id: leanAnim
                target: cursorBody
                property: "rotation"
                easing.type: Easing.OutQuad
            }
            NumberAnimation {
                target: cursorBody
                property: "rotation"
                to: 0
                duration: 140
                easing.type: Easing.OutBack
            }
        }
        onStopped: {
            // Only a completed flight counts as arrival; a stop() caused by
            // hide()/placeAt() leaves us away from the target.
            if (!root._suppressArrived && root._effectiveActive
                    && Math.abs(root.x - root._targetX) < 0.5
                    && Math.abs(root.y - root._targetY) < 0.5) {
                if (root.pulseOnArrive)
                    root.pulse()
                root.arrived()
            }
        }
    }

    // Pulse rings, centred on the tip (root is 0x0, so centre == tip).
    Rectangle {
        id: ring1
        anchors.centerIn: parent
        width: 14
        height: 14
        radius: width / 2
        color: "transparent"
        border.width: 2
        border.color: root.agentColor
        opacity: 0
        scale: 0.4
    }
    Rectangle {
        id: ring2
        anchors.centerIn: parent
        width: 14
        height: 14
        radius: width / 2
        color: "transparent"
        border.width: 2
        border.color: root.agentColor
        opacity: 0
        scale: 0.4
    }

    ParallelAnimation {
        id: pulseAnim
        ParallelAnimation {
            NumberAnimation {
                target: ring1
                property: "scale"
                from: 0.4
                to: 2.6
                duration: 520
                easing.type: Easing.OutCubic
            }
            NumberAnimation {
                target: ring1
                property: "opacity"
                from: 0.85
                to: 0
                duration: 520
                easing.type: Easing.OutQuad
            }
        }
        SequentialAnimation {
            PauseAnimation { duration: 140 }
            ParallelAnimation {
                NumberAnimation {
                    target: ring2
                    property: "scale"
                    from: 0.4
                    to: 2.2
                    duration: 460
                    easing.type: Easing.OutCubic
                }
                NumberAnimation {
                    target: ring2
                    property: "opacity"
                    from: 0.6
                    to: 0
                    duration: 460
                    easing.type: Easing.OutQuad
                }
            }
        }
        onStopped: root.pulseFinished()
    }

    // Cursor body: everything that bobs/leans, tip at (0,0).
    Item {
        id: cursorBody
        transformOrigin: Item.TopLeft

        // Idle bobbing, paused while flying. Finite (a24): an
        // infinite bob kept the scene graph awake at vsync forever
        // for a parked cursor, competing with playback. Two cycles
        // (~3.6s) after arrival/flight, then the cursor rests;
        // the next flight toggles `running` and replays it.
        SequentialAnimation on y {
            running: root._effectiveActive && root.visible && root.idleBobbing
                     && !root.reducedMotion && !root.flying
            loops: 2
            NumberAnimation { from: 0; to: 2.5; duration: 900; easing.type: Easing.InOutSine }
            NumberAnimation { from: 2.5; to: 0; duration: 900; easing.type: Easing.InOutSine }
        }

        // Soft shadow blob under the arrow.
        Canvas {
            x: 2
            y: 3
            width: 26
            height: 34
            opacity: 0.35
            onPaint: {
                var ctx = getContext("2d")
                ctx.reset()
                ctx.beginPath()
                ctx.moveTo(1, 1)
                ctx.lineTo(1, 25)
                ctx.lineTo(7.5, 19.5)
                ctx.lineTo(11, 29)
                ctx.lineTo(15, 27.5)
                ctx.lineTo(11.5, 18)
                ctx.lineTo(19, 18)
                ctx.closePath()
                ctx.fillStyle = "#000000"
                ctx.fill()
            }
        }

        // The arrow itself, tip at (0,0), filled with the agent colour.
        Canvas {
            id: arrow
            width: 26
            height: 34
            onPaint: {
                var ctx = getContext("2d")
                ctx.reset()
                ctx.beginPath()
                ctx.moveTo(1, 1)
                ctx.lineTo(1, 25)
                ctx.lineTo(7.5, 19.5)
                ctx.lineTo(11, 29)
                ctx.lineTo(15, 27.5)
                ctx.lineTo(11.5, 18)
                ctx.lineTo(19, 18)
                ctx.closePath()
                ctx.fillStyle = root.agentColor
                ctx.fill()
                ctx.lineWidth = 1.6
                ctx.strokeStyle = "#ffffff"
                ctx.stroke()
            }
            Connections {
                target: root
                function onAgentColorChanged() { arrow.requestPaint() }
            }
        }

        // Label chip: "● Nome — ação".
        Rectangle {
            id: chip
            visible: root.showLabel
                     && (root.agentName.length > 0 || root.label.length > 0)
            x: root.labelOnLeft ? -width - 10 : 16
            y: 20
            width: Math.min(240, chipText.implicitWidth + 18)
            height: chipText.implicitHeight + 8
            radius: height / 2
            color: root.agentColor
            border.width: 1
            border.color: Qt.rgba(1, 1, 1, 0.65)
            opacity: 0.95

            Behavior on x {
                NumberAnimation { duration: 160; easing.type: Easing.OutQuad }
            }

            Text {
                id: chipText
                anchors.centerIn: parent
                width: Math.min(implicitWidth, 222)
                elide: Text.ElideRight
                maximumLineCount: 1
                color: "#ffffff"
                font.pixelSize: 11
                font.bold: true
                text: {
                    if (root.agentName.length > 0 && root.label.length > 0)
                        return root.agentName + " — " + root.label
                    return root.agentName.length > 0 ? root.agentName : root.label
                }
            }
        }
    }
}
