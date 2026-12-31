/*
    SPDX-FileCopyrightText: 2020-2021 Jean-Baptiste Mardelle
    SPDX-FileCopyrightText: 2020 Sashmita Raghav

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
pragma ComponentBehavior: Bound
import QtQuick 2.15
import QtQuick.Controls 2.15

import org.kde.ki18n

import org.kde.kdenlive as K

Item {
    id: subtitleRoot
    // Viewport culling, same quantized scheme as the guide lines in
    // Timeline.qml: the window changes once per viewport width scrolled and
    // [(w-1)*width, (w+2)*width] always covers the visible viewport, so
    // delegates are prefetched one viewport ahead in each direction. The
    // Repeater is not virtualized, so without this every subtitle in the
    // project stays visible, hoverable and in the scene-graph traversal.
    // Editing/grabbed/dragged subtitles are exempt: highlightSub() can put
    // an off-screen subtitle into edit mode, and culling a delegate mid-drag
    // would drop its MouseArea release.
    readonly property int cullWindow: Math.floor(timelineScrollView.contentX / Math.max(1, timelineScrollView.width))
    readonly property int effectiveStartFrame: fakeStartFrame === -1 ? startFrame : fakeStartFrame
    readonly property bool inCullWindow: (effectiveStartFrame + duration) * timeScale > (cullWindow - 1) * timelineScrollView.width
                                         && effectiveStartFrame * timeScale < (cullWindow + 2) * timelineScrollView.width
    visible: (inCullWindow && height > 0) || isGrabbed || isUserInteracting || subtitleBase.textEditBegin
    z: selected ? 30 : 20

    required property K.TimelineController timeline
    required property K.TimelineItemModel controller
    required property bool isPanning
    required property double timeScale
    required property int snapping
    required property Flickable timelineScrollView
    required property K.MonitorProxy monitorProxy
    required property var groupTrimData

    readonly property bool isUserInteracting: subtitleClipArea.pressed || startMouseArea.pressed || endMouseArea.pressed

    property int oldStartX
    property int startFrame
    property int fakeStartFrame
    property int endFrame
    property int subId
    property int duration : endFrame - startFrame
    property string subtitle
    property bool selected
    property bool isGrabbed: false
    property int subLayer
    property int handleWidth: Math.max(2, Math.ceil(K.UiUtils.baseSizeMedium / 4))
    y: height * subLayer

    signal subtitleMoving(var subtitleItem)
    signal setGroupTrimData(var data)
    signal editSubtitle(int id, string newText, string oldText)
    signal showSubtitleClipMenu()
    signal continuousScrolling(int x, int y, int upMove)

    function editText()
    {
        subtitleBase.textEditBegin = true
    }

    onSubLayerChanged: {
        y = height * subLayer
    }
    
    onHeightChanged: {
        y = height * subLayer
    }

    onFakeStartFrameChanged: {
        if (subtitleRoot.fakeStartFrame == -1) {
            // Restore binding
            subtitleBase.x = Qt.binding(function () {
                return subtitleRoot.startFrame * subtitleRoot.timeScale
            })
        } else {
            subtitleBase.x = subtitleRoot.fakeStartFrame * subtitleRoot.timeScale
        }
    }

    onStartFrameChanged: {
        if (!subtitleClipArea.pressed) {
            subtitleClipArea.x = startFrame * subtitleRoot.timeScale
        }
    }

    onTimeScaleChanged: {
        subtitleClipArea.x = startFrame * subtitleRoot.timeScale;
    }

    onIsGrabbedChanged: {
        if (subtitleRoot.isGrabbed) {
            grabItem()
        } else {
            timeline.showToolTip()
            subtitleClipArea.focus = false
        }
    }

    onSelectedChanged: {
        if (!selected && isGrabbed) {
            //timeline.grabCurrent()
        }
        if (subtitleBase.textEditBegin) {
            // End editing on focus change. Commit first: deactivating the
            // Loader destroys the TextField without editingFinished, which
            // would silently drop the typed text.
            if (subtitleEditLoader.item) {
                subtitleEditLoader.item.commitEdit() // qmllint disable missing-property
            }
            subtitleBase.textEditBegin = false
        }
    }

    function grabItem() {
        subtitleClipArea.forceActiveFocus()
        subtitleClipArea.focus = true
    }

    MouseArea {
            // Clip shifting
            id: subtitleClipArea
            x: subtitleRoot.startFrame * subtitleRoot.timeScale
            height: parent.height
            width: subtitleBase.width
            hoverEnabled: !subtitleRoot.isPanning
            enabled: !subtitleRoot.isPanning
            property int newStart: -1
            property int diff: -1
            property int oldLayer
            property int oldStartFrame
            property int snappedFrame
            property int snappedLayer
            // Used for continuous scrolling
            property int incrementalOffset
            property double delta: -1
            property double oldDelta: 0
            property bool startMove: false
            visible: K.Core.activeTool === K.ToolType.SelectTool
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            cursorShape: (pressed ? Qt.ClosedHandCursor : ((startMouseArea.drag.active || endMouseArea.drag.active)? Qt.SizeHorCursor: Qt.PointingHandCursor));
            drag.axis: Drag.XAxis | Drag.YAxis
            drag.smoothed: false
            drag.minimumX: 0
            onEntered: {
                if (subtitleRoot.isPanning) return
                subtitleRoot.timeline.showKeyBinding(KI18n.i18n("<b>Double click</b> to edit text"))
            }
            onExited: {
                if (subtitleRoot.isPanning) return
                subtitleRoot.timeline.showKeyBinding()
            }
            onPressed: mouse => {
                if (mouse.modifiers & Qt.ControlModifier && (K.Core.activeTool === K.ToolType.SelectTool || K.Core.activeTool === K.ToolType.RippleTool)) {
                    mouse.accepted = false
                    return
                }
                subtitleRoot.oldStartX = subtitleRoot.timelineScrollView.contentX + mapToItem(subtitleRoot.timelineScrollView, mouseX, 0).x
                oldStartFrame = subtitleRoot.startFrame
                oldLayer = subtitleRoot.subLayer
                snappedFrame = oldStartFrame
                snappedLayer = oldLayer
                x = subtitleBase.x
                startMove = mouse.button & Qt.LeftButton
                if (startMove) {
                    subtitleRoot.subtitleMoving(subtitleClipArea)
                    incrementalOffset = 0
                }
                if (subtitleRoot.timeline.selection.indexOf(subtitleRoot.subId) === -1) {
                    subtitleRoot.controller.requestAddToSelection(subtitleRoot.subId, !(mouse.modifiers & Qt.ShiftModifier))
                    subtitleRoot.timeline.showAsset(subtitleRoot.subId);
                } else if (mouse.modifiers & Qt.ShiftModifier) {
                    subtitleRoot.controller.requestRemoveFromSelection(subtitleRoot.subId)
                } else {
                    subtitleRoot.timeline.showAsset(subtitleRoot.subId)
                }
                subtitleRoot.timeline.activeTrack = -2
                subtitleRoot.timeline.activeSubLayer = subtitleRoot.subLayer
            }
            function checkOffset(offset) {
                if (pressed && !subtitleBase.textEditBegin && startMove) {
                    incrementalOffset += offset
                    newStart = Math.max(0, oldStartFrame + (subtitleRoot.timelineScrollView.contentX + mapToItem(subtitleRoot.timelineScrollView, mouseX, 0).x + incrementalOffset - subtitleRoot.oldStartX)/ subtitleRoot.timeScale)
                    snappedFrame = subtitleRoot.controller.suggestSubtitleMove(subtitleRoot.subId, subtitleRoot.subLayer, newStart, subtitleRoot.monitorProxy.position, subtitleRoot.snapping)
                    subtitleRoot.continuousScrolling(subtitleRoot.timelineScrollView.contentX + mapToItem(subtitleRoot.timelineScrollView, mouseX, 0).x + incrementalOffset, subtitleRoot.timeScale, 10)
                }
            }
            onPositionChanged: (mouse) => {
                incrementalOffset = 0
                checkOffset(0)

                // Hover also fires onPositionChanged: without this guard,
                // touching the bottom edge (layerOffset >= 1) moved the
                // subtitle to another layer with no button pressed. A zero
                // height also made layerOffset Infinity/NaN.
                if (!pressed || !startMove || subtitleRoot.height <= 0) {
                    return
                }
                var layerOffset = mouse.y / subtitleRoot.height
                if (layerOffset >= 1 || layerOffset <= 0) {
                    let newLayer = Math.min(subtitleRoot.subLayer + layerOffset, subtitleRoot.timeline.maxSubLayer)
                    newLayer = Math.max(0, newLayer)
                    snappedLayer = Math.floor(newLayer)
                    subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, snappedLayer, snappedFrame, true, false)
                }
            }
            onReleased: mouse => {
                subtitleRoot.subtitleMoving(undefined)
                if (subtitleBase.textEditBegin) {
                    mouse.accepted = false
                    return
                }
                if (startMove) {
                    startMove = false
                    if (subtitleBase.x < 0)
                        subtitleBase.x = 0
                    // if mouse out of the bottom of the SubtitleTrack with shift pressed, snappedLayer++
                    if (mouse.y > subtitleRoot.height && mouse.modifiers & Qt.ShiftModifier) {
                        snappedLayer++
                    }
                    subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, oldLayer, oldStartFrame, false, false)
                    subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, snappedLayer, snappedFrame, true, true, true)
                    x = snappedFrame * subtitleRoot.timeScale
                }
            }
            onCanceled: {
                // No release: subtitleMoving(undefined) was never emitted
                // (continuous-scroll/drag state stuck) and the preview layer
                // move was never reverted.
                subtitleRoot.subtitleMoving(undefined)
                if (startMove) {
                    startMove = false
                    subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, oldLayer, oldStartFrame, true, false)
                    x = oldStartFrame * subtitleRoot.timeScale
                }
            }
            onClicked: mouse => {
                if (mouse.button == Qt.RightButton) {
                    subtitleRoot.showSubtitleClipMenu()
                }
            }
            onDoubleClicked: {
                subtitleBase.textEditBegin = true
            }
            Keys.onShortcutOverride: event => {
                event.accepted = subtitleRoot.isGrabbed && (event.key === Qt.Key_Left || event.key === Qt.Key_Right || event.key === Qt.Key_Up || event.key === Qt.Key_Down || event.key === Qt.Key_Escape)
            }
            Keys.onLeftPressed: event => {
                var offset = event.modifiers === Qt.ShiftModifier ? K.Core.getCurrentFps() : 1
                if (subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, subtitleRoot.subLayer, subtitleRoot.startFrame - offset, true, true, true)) {
                    subtitleRoot.timeline.showToolTip(KI18n.i18n("Position: %1", subtitleRoot.timeline.simplifiedTC(subtitleRoot.startFrame)));
                }
            }
            Keys.onRightPressed: event => {
                var offset = event.modifiers === Qt.ShiftModifier ? K.Core.getCurrentFps() : 1
                if (subtitleRoot.controller.requestSubtitleMove(subtitleRoot.subId, subtitleRoot.subLayer, subtitleRoot.startFrame + offset, true, true, true)) {
                    subtitleRoot.timeline.showToolTip(KI18n.i18n("Position: %1", subtitleRoot.timeline.simplifiedTC(subtitleRoot.startFrame)));
                }
            }
            /*Keys.onUpPressed: {
                controller.requestClipMove(subtitleRoot.subId, controller.getNextTrackId(subtitleRoot.trackId), subtitleRoot.startFrame, true, true, true);
            }
            Keys.onDownPressed: {
                controller.requestClipMove(subtitleRoot.subId, controller.getPreviousTrackId(subtitleRoot.trackId), subtitleRoot.startFrame, true, true, true);
            }*/
            Keys.onEscapePressed: {
                subtitleRoot.timeline.grabCurrent()
                //focus = false
            }
        }
    Item {
        id: subtitleBase
        property bool textEditBegin: false
        height: subtitleRoot.height
        width: subtitleRoot.duration * subtitleRoot.timeScale // to make width change wrt timeline scale factor
        x: subtitleRoot.startFrame * subtitleRoot.timeScale;
        clip: true
        // Display state is a plain Text; the editable TextField (text
        // layout, cursor, selection machinery) is only instantiated for
        // the one subtitle being edited, not for every delegate in the
        // (non-virtualized) Repeater.
        Rectangle {
            anchors.fill: parent
            color: subtitleRoot.timeline.subtitlesLocked ? "#ff6666" : '#ccccff'
            border {
                color: subtitleRoot.selected ? subtitleRoot.timeline.selectionColor : "#000"
                width: subtitleRoot.isGrabbed ? 8 : 2
            }
            visible: !subtitleBase.textEditBegin
            // The Text (word-wrap + elide layout on every width change, i.e.
            // every zoom step) only exists inside the cull window and above
            // the same minimum width clips use for their views
            // (Timeline.minClipWidthForViews): below it the text is an
            // unreadable elided stub, while the rectangle above still shows
            // the subtitle's extent. A Loader, not visible:false, so the
            // layout really is skipped for off-window delegates.
            Loader {
                anchors.fill: parent
                active: subtitleRoot.inCullWindow && !subtitleBase.textEditBegin
                        && subtitleBase.width >= 1.5 * K.UiUtils.baseSizeMedium
                sourceComponent: Text {
                    font: K.UiUtils.smallestReadableFont
                    text: subtitleRoot.subtitle
                    color: 'black'
                    opacity: subtitleRoot.timeline.subtitlesDisabled ? 0.5 : 1
                    wrapMode: Text.WordWrap
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    elide: Text.ElideRight
                    clip: true
                }
            }
        }
        Loader {
            id: subtitleEditLoader
            anchors.fill: parent
            active: subtitleBase.textEditBegin
            sourceComponent: TextField {
                font: K.UiUtils.smallestReadableFont
                activeFocusOnPress: true
                selectByMouse: true
                text: subtitleRoot.subtitle
                wrapMode: TextField.WordWrap
                horizontalAlignment: displayText == text ? TextInput.AlignHCenter : TextInput.AlignLeft
                color: 'black'
                padding: 0
                background: Rectangle {
                    color: "#fff"
                    border {
                        color: subtitleRoot.selected ? subtitleRoot.timeline.selectionColor : "#000"
                        width: subtitleRoot.isGrabbed ? 8 : 2
                    }
                }
                property bool editCommitted: false
                function commitEdit() {
                    if (!editCommitted && subtitleRoot.subtitle != text) {
                        editCommitted = true
                        subtitleRoot.editSubtitle(subtitleRoot.subId, text, subtitleRoot.subtitle)
                    }
                }
                onEditingFinished: {
                    focus = false
                    commitEdit()
                    subtitleBase.textEditBegin = false
                }
                Component.onCompleted: {
                    selectAll()
                    forceActiveFocus()
                }
            }
        }
    }
    Item {
        // start position resize handle
        id: leftstart
        width: K.UiUtils.baseSizeMedium
        height: subtitleBase.height
        anchors.top: subtitleBase.top
        anchors.left: subtitleBase.left
        visible: true
        MouseArea {
            // Left resize handle to change start timing
            id: startMouseArea
            anchors.fill: parent
            hoverEnabled: !subtitleRoot.isPanning
            enabled: !subtitleRoot.isPanning
            visible: K.Core.activeTool === K.ToolType.SelectTool
            property int newStart: subtitleRoot.startFrame
            property int newDuration: subtitleRoot.duration
            property int originalDuration: subtitleRoot.duration
            property int oldMouseX
            property int oldStartFrame: 0
            property bool shiftTrim: false
            acceptedButtons: Qt.LeftButton
            drag.axis: Drag.XAxis
            drag.smoothed: false
            cursorShape: containsMouse || pressed ? Qt.SizeHorCursor : Qt.ClosedHandCursor;
            drag.target: leftstart
            onPressed: mouse => {
                if (mouse.modifiers & Qt.ControlModifier && (K.Core.activeTool === K.ToolType.SelectTool || K.Core.activeTool === K.ToolType.RippleTool)) {
                    mouse.accepted = false
                    return
                }
                oldMouseX = mouseX
                leftstart.anchors.left = undefined
                oldStartFrame = subtitleRoot.startFrame // the original start frame of subtitle
                originalDuration = subtitleRoot.duration
                newDuration = subtitleRoot.duration
                shiftTrim = mouse.modifiers & Qt.ShiftModifier
                if (!shiftTrim && (subtitleRoot.controller.isInGroup(subtitleRoot.subId) || subtitleRoot.controller.hasMultipleSelection())) {
                    subtitleRoot.setGroupTrimData(subtitleRoot.controller.getGroupData(subtitleRoot.subId))
                }
            }
            onPositionChanged: {
                if (pressed) {
                    newDuration = subtitleRoot.endFrame - Math.round(leftstart.x / subtitleRoot.timeScale)
                    if (newDuration != originalDuration && subtitleBase.x >= 0) {
                        const frame = subtitleRoot.timeline.requestItemResizePreview(subtitleRoot.subId, newDuration, false, subtitleRoot.snapping, shiftTrim);
                        if (frame > 0) {
                            newStart = subtitleRoot.endFrame - frame
                        }
                    }
                }
            }
            onReleased: {
                trimIn.opacity = 0
                leftstart.anchors.left = subtitleBase.left
                if (oldStartFrame != newStart) {
                    if (shiftTrim || (subtitleRoot.groupTrimData == undefined || K.Core.activeTool === K.ToolType.RippleTool)) {
                        subtitleRoot.timeline.revertResizePreview()
                        subtitleRoot.controller.requestItemResize(subtitleRoot.subId, subtitleRoot.endFrame - newStart, false, true, -1, shiftTrim);
                    } else {
                        const updatedGroupData = subtitleRoot.controller.getGroupData(subtitleRoot.subId)
                        subtitleRoot.timeline.revertResizePreview()
                        subtitleRoot.controller.processGroupResize(subtitleRoot.groupTrimData, updatedGroupData, false)
                    }
                } else {
                    subtitleRoot.timeline.revertResizePreview()
                }
                subtitleRoot.setGroupTrimData(undefined)
            }
            onCanceled: {
                // The press was taken away (popup, focus change...): there is no release, drop the trim preview
                trimIn.opacity = 0
                leftstart.anchors.left = subtitleBase.left
                subtitleRoot.timeline.revertResizePreview()
                subtitleRoot.setGroupTrimData(undefined)
            }
            onEntered: {
                if (!pressed) {
                    trimIn.opacity = 1
                    subtitleRoot.timeline.showKeyBinding(KI18n.i18n("<b>Drag</b> to resize"))
                }
            }
            onExited: {
                if (!pressed) {
                    trimIn.opacity = 0
                }
                if (!subtitleClipArea.containsMouse) {
                    subtitleRoot.timeline.showKeyBinding()
                }
            }

            Rectangle {
                id: trimIn
                anchors.left: parent.left
                width: subtitleRoot.handleWidth
                height: parent.height
                color: 'lawngreen'
                opacity: 0
                Drag.active: startMouseArea.drag.active
                Drag.proposedAction: Qt.MoveAction
                //visible: startMouseArea.pressed
            }
        }
    }
    
    Item {
        // end position resize handle
        id: rightend
        width: K.UiUtils.baseSizeMedium
        height: subtitleBase.height
        //x: subtitleRoot.endFrame * timeScale
        anchors.right: subtitleBase.right
        anchors.top: subtitleBase.top
        //Drag.active: endMouseArea.drag.active
        //Drag.proposedAction: Qt.MoveAction
        visible: true
        MouseArea {
            // Right resize handle to change end timing
            id: endMouseArea
            anchors.fill: parent
            hoverEnabled: !subtitleRoot.isPanning
            enabled: !subtitleRoot.isPanning
            visible: K.Core.activeTool === K.ToolType.SelectTool
            property bool sizeChanged: false
            property int oldMouseX
            acceptedButtons: Qt.LeftButton
            property int newDuration: subtitleRoot.duration
            property int originalDuration
            property bool shiftTrim: false
            cursorShape: containsMouse || pressed ? Qt.SizeHorCursor : Qt.ClosedHandCursor;
            drag.target: rightend
            drag.axis: Drag.XAxis
            drag.smoothed: false

            onPressed: mouse => {
                if (mouse.modifiers & Qt.ControlModifier && (K.Core.activeTool === K.ToolType.SelectTool || K.Core.activeTool === K.ToolType.RippleTool)) {
                    mouse.accepted = false
                    return
                }
                newDuration = subtitleRoot.duration
                originalDuration = subtitleRoot.duration
                //rightend.anchors.right = undefined
                oldMouseX = mouseX
                shiftTrim = mouse.modifiers & Qt.ShiftModifier
                if (!shiftTrim && (subtitleRoot.controller.isInGroup(subtitleRoot.subId) || subtitleRoot.controller.hasMultipleSelection())) {
                    subtitleRoot.setGroupTrimData(subtitleRoot.controller.getGroupData(subtitleRoot.subId))
                }
            }
            onPositionChanged: {
                if (pressed) {
                    if ((mouseX != oldMouseX && subtitleRoot.duration > 1) || (subtitleRoot.duration <= 1 && mouseX > oldMouseX)) {
                        sizeChanged = true
                        //duration = subtitleBase.width + (mouseX - oldMouseX)/ timeline.scaleFactor
                        newDuration = Math.round((subtitleBase.width + mouseX - oldMouseX) / subtitleRoot.timeScale)
                        // Preview the resize, without logging it
                        const frame = subtitleRoot.timeline.requestItemResizePreview(subtitleRoot.subId, newDuration, true, subtitleRoot.snapping, shiftTrim);
                        if (frame > 0) {
                            newDuration = frame
                        }
                    }
                }
            }
            onReleased: {
                trimOut.opacity = 0
                rightend.anchors.right = subtitleBase.right
                if (mouseX != oldMouseX || sizeChanged) {
                    if (shiftTrim || (subtitleRoot.groupTrimData == undefined || K.Core.activeTool === K.ToolType.RippleTool)) {
                        subtitleRoot.timeline.revertResizePreview()
                        subtitleRoot.controller.requestItemResize(subtitleRoot.subId, newDuration, true, true, -1, shiftTrim)
                    } else {
                        const updatedGroupData = subtitleRoot.controller.getGroupData(subtitleRoot.subId)
                        subtitleRoot.timeline.revertResizePreview()
                        subtitleRoot.controller.processGroupResize(subtitleRoot.groupTrimData, updatedGroupData, true)
                    }
                    sizeChanged = false
                } else {
                    subtitleRoot.timeline.revertResizePreview()
                }
                subtitleRoot.setGroupTrimData(undefined)
            }
            onCanceled: {
                // The press was taken away (popup, focus change...): there is no release, drop the trim preview
                trimOut.opacity = 0
                rightend.anchors.right = subtitleBase.right
                sizeChanged = false
                subtitleRoot.timeline.revertResizePreview()
                subtitleRoot.setGroupTrimData(undefined)
            }
            onEntered: {
                if (!pressed) {
                    trimOut.opacity = 1
                    subtitleRoot.timeline.showKeyBinding(KI18n.i18n("<b>Drag</b> to resize"))
                }
            }
            onExited: {
                if (!pressed) {
                    trimOut.opacity = 0
                }
                if (!subtitleClipArea.containsMouse) {
                    subtitleRoot.timeline.showKeyBinding()
                }
            }

            Rectangle {
                id: trimOut
                anchors.right: parent.right
                width: subtitleRoot.handleWidth
                height: parent.height
                color: 'red'
                opacity: 0
                Drag.active: endMouseArea.drag.active
                Drag.proposedAction: Qt.MoveAction
                //visible: endMouseArea.pressed
            }
        }
    }
}
