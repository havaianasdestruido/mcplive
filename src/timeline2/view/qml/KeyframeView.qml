/*
    SPDX-FileCopyrightText: 2017 Jean-Baptiste Mardelle
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
pragma ComponentBehavior: Bound

import QtQuick 2.15

import org.kde.kdenlive as K

Rectangle
{
    id: keyframeContainer
    property int kfrCount : keyframes.count
    anchors.fill: parent
    color: Qt.rgba(1,1,0.8, 0.3)
    property int activeIndex
    property int inPoint
    property int outPoint
    property int clipId
    property int modelStart
    property bool selected
    property var kfrModel
    property var kfrModelList
    property int scrollStart
    property int timelineScrollViewWidth
    property real timeScale
    property bool isPanning
    property var timeline
    property alias kfrCanvas: keyframecanvas
    signal seek(int position)
    signal blockAutoScroll(bool enabled)

    // One palette for all delegates (was one SystemPalette per keyframe).
    SystemPalette { id: activePalette }

    onKfrCountChanged: {
        keyframecanvas.requestPaint()
    }

    onInPointChanged: {
        keyframecanvas.requestPaint()
    }

    onOutPointChanged: {
        keyframecanvas.requestPaint()
    }

    function resetSelection() {
        kfrModel.setActiveKeyframe(-1)
        keyframeContainer.activeIndex = -1
        keyframeContainer.focus = false
        kfrModel.setSelectedKeyframe(-1, false)
    }

    Keys.onShortcutOverride: (event) => {
        let oldFrame
        let newPos
        let emptyValue
        if (event.key === Qt.Key_Left) {
            let kfr = keyframes.itemAt(kfrModel.activeKeyframe) as K.KeyframeDelegate
            if (event.modifiers & Qt.AltModifier) {
                kfrModel.setActiveKeyframe(Math.max(0, --activeIndex))
                let activeKeyframe = keyframes.itemAt(kfrModel.activeKeyframe) as K.KeyframeDelegate
                seek(activeKeyframe.frame + keyframeContainer.modelStart - keyframeContainer.inPoint)
            } else {
                let activeKeyframe = keyframes.itemAt(activeIndex) as K.KeyframeDelegate
                oldFrame = activeKeyframe.frame
                newPos = Math.max(oldFrame - 1 - keyframeContainer.inPoint, 0)
                if (newPos !== oldFrame) {
                    keyframeContainer.kfrModelList.moveKeyframe(oldFrame, newPos, emptyValue, true)
                    keyframecanvas.requestPaint()
                }
            }
            event.accepted = true
        }
        else if (event.key === Qt.Key_Right) {
            if (event.modifiers & Qt.AltModifier) {
                kfrModel.setActiveKeyframe(Math.min(keyframes.count - 1, ++activeIndex))
                let activeKeyframe = keyframes.itemAt(kfrModel.activeKeyframe) as K.KeyframeDelegate
                seek(activeKeyframe.frame + keyframeContainer.modelStart - keyframeContainer.inPoint)
            } else {
                let activeKeyframe = keyframes.itemAt(activeIndex) as K.KeyframeDelegate
                oldFrame = activeKeyframe.frame
                newPos = Math.min(oldFrame + 1 - keyframeContainer.inPoint, keyframeContainer.outPoint - keyframeContainer.inPoint)
                if (newPos !== oldFrame) {
                    keyframeContainer.kfrModelList.moveKeyframe(oldFrame, newPos, emptyValue, true)
                    keyframecanvas.requestPaint()
                }
            }
            event.accepted = true
        }
        else if (event.key === Qt.Key_Return || event.key === Qt.Key_Escape) {
            keyframeContainer.focus = false
            event.accepted = true
        }
        if ((event.key === Qt.Key_Plus) && !(event.modifiers & Qt.ControlModifier)) {
            let activeKeyframe = keyframes.itemAt(activeIndex) as K.KeyframeDelegate
            let newVal = Math.min(activeKeyframe.value / parent.height + .05, 1)
            kfrModel.updateKeyframe(activeKeyframe.frame, newVal, true)
            event.accepted = true
        }
        else if ((event.key === Qt.Key_Minus) && !(event.modifiers & Qt.ControlModifier)) {
            let activeKeyframe = keyframes.itemAt(activeIndex) as K.KeyframeDelegate
            let newVal = Math.max(activeKeyframe.value / parent.height - .05, 0)
            kfrModel.updateKeyframe(activeKeyframe.frame, newVal, true)
            event.accepted = true
        } else {
            event.accepted = false
        }
    }
    Item {
        // Keyframes container
        anchors.fill: parent
        z: 5
        visible: keyframeContainer.selected && keyframeContainer.width > K.UiUtils.baseSizeMedium * 3
                 && (keyframeContainer.kfrCount < (keyframeContainer.width / K.UiUtils.baseSizeMedium)) && keyframeContainer.kfrCount > 1
        Repeater {
            id: keyframes
            model: keyframeContainer.kfrModel
            K.KeyframeDelegate {
                id: keyframe
                timeScale: keyframeContainer.timeScale
                kfrModel: keyframeContainer.kfrModel
                kfrModelList: keyframeContainer.kfrModelList
                timeline: keyframeContainer.timeline
                keyframeModelOffset: keyframeContainer.modelStart
                parentInPoint: keyframeContainer.inPoint
                allowUserInteraction: !keyframeContainer.isPanning
                parentItemId: keyframeContainer.clipId
                keyframeContainerWidth: keyframeContainer.width
                keyframeContainerHeight: keyframeContainer.height
                mouseInsideView: kfViewHoverHandler.hovered
                highlightColor: activePalette.highlight
                textColor: activePalette.text

                onRequestRepaint: {
                    keyframecanvas.requestPaint()
                }

                onSeek: (position) => {
                    keyframeContainer.seek(position)
                }

                onSeekToIx: (ix) => {
                    keyframeContainer.seek((keyframes.itemAt(ix) as K.KeyframeDelegate).frame + keyframe.keyframeModelOffset - keyframe.parentInPoint)
                }

                onKeyframeSelected: (index, add, setActive) => {
                    keyframeContainer.kfrModel.setActiveKeyframe(setActive ? keyframe.index : -1)
                    keyframeContainer.activeIndex = setActive ? index : -1
                    keyframeContainer.kfrModel.setSelectedKeyframe(keyframe.index, add)
                }

                onResetSelection: { keyframeContainer.resetSelection() }

                onIsUserInteractingChanged: { keyframeContainer.blockAutoScroll(isUserInteracting) }

                onFocusKeyframeContainer: () => {
                    keyframeContainer.focus = true
                    keyframeContainer.forceActiveFocus()
                }
            }
        }
    }
    Canvas {
        id: keyframecanvas
        contextType: "2d"
        renderStrategy: Canvas.Threaded
        property int offset: keyframeContainer.scrollStart < 0 || parent.width <= keyframeContainer.timelineScrollViewWidth ? 0 : keyframeContainer.scrollStart
        anchors.left: parent.left
        anchors.leftMargin: offset
        width: keyframeContainer.kfrCount > 0 ? Math.min(parent.width, keyframeContainer.timelineScrollViewWidth) : 0
        height: keyframeContainer.kfrCount > 0 ? parent.height : 0
        opacity: keyframeContainer.selected ? 1 : 0.5
        // Draw the curve directly, creating PathElement objects in each paint would leak them since they have a parent.
        // Scalar args: the old {x:..., y:...} literals allocated a JS object per segment per paint.
        function lineTo(ctx, x, y) {
            ctx.lineTo(x, y)
        }
        function quadTo(ctx, cx, cy, x, y) {
            ctx.quadraticCurveTo(cx, cy, x, y)
        }
        function cubicTo(ctx, c1x, c1y, c2x, c2y, x, y) {
            ctx.bezierCurveTo(c1x, c1y, c2x, c2y, x, y)
        }

        onPaint: {
            if (keyframeContainer.kfrCount < 1) {
                return
            }
            var ctx = getContext("2d");
            ctx.beginPath()
            ctx.fillStyle = Qt.rgba(0,0,0.8, 0.5);
            ctx.moveTo(0, keyframeContainer.parent.height)

            let previousKeyframe = keyframes.itemAt(0) as K.KeyframeDelegate
            let currentKeyframe = keyframes.count > 1 ? keyframes.itemAt(1) as K.KeyframeDelegate : null
            let xpos = previousKeyframe.pixelPos
            let ypos = previousKeyframe.pixelValue
            // Add first curve point
            lineTo(ctx, xpos, ypos)

            // Sliding window: one itemAt() per segment instead of 3-4.
            let beforePreviousKeyframe = null
            for(let i = 1; i < keyframes.count; i++)
            {
                let nextKeyframe = i + 1 < keyframes.count ? keyframes.itemAt(i + 1) as K.KeyframeDelegate : null
                if (nextKeyframe && nextKeyframe.pixelPos < offset) {
                    beforePreviousKeyframe = previousKeyframe
                    previousKeyframe = currentKeyframe
                    currentKeyframe = nextKeyframe
                    continue;
                }
                xpos = currentKeyframe.pixelPos - offset
                let alpha = 0.5
                let type = previousKeyframe.frameType
                let prevX = 0
                let prevY = 0
                let lastX = 0
                let newX = 0
                let newY = 0
                let step = 0
                let delta = 0
                let factor
                let maximum

                switch (type) {
                    case KeyframeType.Discrete:
                        // discrete
                        lineTo(ctx, xpos, ypos)
                        break;
                    case KeyframeType.Curve:
                    case KeyframeType.CurveSmooth:
                    {
                        // curve
                        if (type == KeyframeType.CurveSmooth) {
                            alpha = 0.6
                        } else {
                            alpha = 1.
                        }
                        ypos = currentKeyframe.pixelValue
                        let nextxpos = 0
                        let nextypos = 0
                        if (i == 0) {
                            lineTo(ctx, xpos, ypos)
                            break;
                        }
                        let nextXOffset
                        let nextYOffset = 0
                        if (i < keyframes.count - 1) {  
                            if (i == 1) {
                                nextXOffset = (nextKeyframe.pixelPos - previousKeyframe.pixelPos) / 3
                                nextYOffset = (nextKeyframe.pixelValue - previousKeyframe.pixelValue) / 3
                            } else {
                                nextXOffset = (nextKeyframe.pixelPos - previousKeyframe.pixelPos) / 6
                                nextYOffset = (nextKeyframe.pixelValue - previousKeyframe.pixelValue) / 6
                            }
                        } else {
                            // Last point in the curve
                            nextXOffset = (xpos - (previousKeyframe.pixelPos - offset)) / 3
                            nextYOffset = (currentKeyframe.pixelValue - previousKeyframe.pixelValue) / 3
                        }
                        nextxpos = xpos - nextXOffset * alpha
                        nextypos = ypos - nextYOffset * alpha
                        let prevXOffset
                        let prevYOffset = 0
                        if (i == 1) {
                            // First point, only one control point
                            quadTo(ctx, nextxpos, nextypos, xpos, ypos)
                            break;
                        } else {
                            prevXOffset = (currentKeyframe.pixelPos - beforePreviousKeyframe.pixelPos) / 6
                            prevYOffset = (currentKeyframe.pixelValue - beforePreviousKeyframe.pixelValue) / 6
                        }
                        let prevxpos = previousKeyframe.pixelPos - offset + prevXOffset * alpha
                        let prevypos = previousKeyframe.pixelValue + prevYOffset * alpha
                        if (i == keyframes.count - 1) {
                            // Last point
                            quadTo(ctx, prevxpos, prevypos, xpos, ypos)
                            break;
                        }
                        cubicTo(ctx, prevxpos, prevypos, nextxpos, nextypos, xpos, ypos)
                        break;
                    }
                    case KeyframeType.CubicIn:
                        // Simulate cubic with Bezier curve, based on empiric testing
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        quadTo(ctx, prevX + (xpos - prevX) *  0.75, prevY, xpos, ypos)
                        break;
                    case KeyframeType.CubicOut:
                        // Simulate cubic with Bezier curve, based on empiric testing
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        quadTo(ctx, prevX, prevY + (ypos - prevY) *  0.75, xpos, ypos)
                        prevY = previousKeyframe.pixelValue
                        break;
                    case KeyframeType.ExponentialIn:
                        // Simulate exponential with Bezier curve, based on empiric testing
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        cubicTo(ctx, prevX + (xpos - prevX) *  1, prevY, xpos, ypos - (ypos - prevY) *  0.5, xpos, ypos)
                        break;
                    case KeyframeType.ExponentialOut:
                        // Simulate exponential with Bezier curve, based on empiric testing
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        cubicTo(ctx, prevX, prevY + (ypos - prevY) *  1, xpos - (xpos - prevX) *  0.5, ypos, xpos, ypos)
                        break;
                    case KeyframeType.CircularIn:
                        // Simulate circular with Bezier curve
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        cubicTo(ctx, prevX + (xpos - prevX) *  0.5522, prevY, xpos, ypos - (ypos - prevY) *  0.5522, xpos, ypos)
                        break;
                    case KeyframeType.CircularOut:
                        // Simulate circular with Bezier curve
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        cubicTo(ctx, prevX, prevY + (ypos - prevY) *  0.5522, xpos - (xpos - prevX) *  0.5522, ypos, xpos, ypos)
                        break;
                    case KeyframeType.BounceIn:
                        // Simulate bounce with Bezier curve, based on empiric testing
                        // Add 3 control points based on i-1
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        step = (xpos - prevX) / 11.
                        delta = currentKeyframe.pixelValue - prevY
                        // Bounce intervals are in steps, a step is the width / 11
                        // 1st touch down at 1 * step
                        // 2nd touch down at 3 * step
                        // 3rd touch down at 7 * step
                        // last touch is the end keyframe
                        lastX = prevX + step / 4
                        newX = prevX + step
                        newY = prevY + delta / 27
                        cubicTo(ctx, lastX, prevY, newX, newY, newX, prevY)
                        // Second kf
                        lastX = newX
                        newX = prevX + 3 * step
                        newY = prevY + delta / 9
                        cubicTo(ctx, lastX, newY, newX, newY, newX, prevY)
                        // Third kf
                        lastX = newX
                        newX = prevX + 7 * step
                        newY = prevY + delta / 3
                        cubicTo(ctx, lastX, newY, newX, newY, newX, prevY)
                        // Last kf
                        lastX = newX
                        newX = xpos - step
                        newY = prevY + delta / 2
                        cubicTo(ctx, lastX, newY, newX, ypos, xpos, ypos)
                        break;
                    case KeyframeType.BounceOut:
                        // Simulate bounce with Bezier curve, based on empiric testing
                        // Add 3 control points based on i-1
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        step = (xpos - prevX) / 11.
                        delta = prevY - currentKeyframe.pixelValue
                        // Bounce intervals are in steps, a step is the width / 11
                        // 1st touch down at 4 * step
                        // 2nd touch down at 8 * step
                        // 3rd touch down at 10 * step
                        // last touch is the end keyframe

                        lastX = prevX + step
                        newX = prevX + 4 * step
                        newY = ypos + delta / 2
                        cubicTo(ctx, lastX, prevY, newX, newY, newX, ypos)
                        // Second kf
                        lastX = newX
                        newX = prevX + 8 * step
                        newY = ypos + delta / 3
                        cubicTo(ctx, lastX, newY, newX, newY, newX, ypos)
                        // Third kf
                        lastX = newX
                        newX = prevX + 10 * step
                        newY = ypos + delta / 9
                        cubicTo(ctx, lastX, newY, newX, newY, newX, ypos)
                        // Last kf
                        lastX = newX
                        newX = xpos
                        newY = ypos + delta / 27
                        cubicTo(ctx, lastX, newY, xpos, newY, xpos, ypos)
                        break;
                    case KeyframeType.ElasticIn:
                        // Simulate elastic with Bezier curve, based on empiric testing
                        // Add 3 control points based on i-1
                        ypos = currentKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        step = xpos - prevX
                        delta = currentKeyframe.pixelValue - prevY
                        // first half is almost flat
                        newX = prevX + step / 2.4
                        lineTo(ctx, newX, prevY)
                        // Second kf
                        lastX = newX
                        newX = newX + step / 6
                        cubicTo(ctx, lastX + step / 20, prevY - Math.cbrt(delta), newX - step / 20, prevY - 2 * Math.cbrt(delta), newX, prevY)
                        // Third kf
                        lastX = newX
                        newX = newX + step / 6
                        factor = delta < 0 ? -1 : 1
                        delta = Math.abs(delta)
                        maximum = factor * Math.sqrt(delta / 2)
                        cubicTo(ctx, lastX + step / 18, prevY + maximum , newX - step / 18, prevY + 3 * maximum, newX, prevY)
                        // Last kf
                        lastX = newX
                        maximum = 6 * (ypos - prevY) * Math.pow(2, 10 * ((lastX - prevX) / step - 1))
                        cubicTo(ctx, lastX + (xpos - lastX) * 0.6, prevY - maximum, xpos - (xpos - lastX) / 6, ypos - maximum, xpos, ypos)
                        break;
                    case KeyframeType.ElasticOut:
                        // Simulate elastic with Bezier curve, based on empiric testing
                        // Add 3 control points based on i-1
                        ypos = previousKeyframe.pixelValue
                        prevX = previousKeyframe.pixelPos - offset
                        prevY = previousKeyframe.pixelValue
                        step = xpos - prevX
                        delta = previousKeyframe.pixelValue - prevY

                        // First kf
                        lastX = prevX
                        newX = prevX + step / 6
                        maximum = 6 * (prevY - ypos) * Math.pow(2, 10 * (.65 - 1))
                        cubicTo(ctx, lastX + (step / 6) / 6, prevY - maximum, newX - (step / 6) * 0.6, ypos - maximum, newX, ypos)

                        // Second kf
                        lastX = newX
                        newX = newX + step / 6
                        factor = delta < 0 ? -1 : 1
                        maximum = factor * Math.sqrt(Math.abs(delta) / 2)
                        cubicTo(ctx, lastX + step / 18, ypos - 3 * maximum , newX - step / 18, ypos - maximum, newX, ypos)

                        // Third kf
                        lastX = newX
                        newX = newX + step / 6
                        cubicTo(ctx, lastX + step / 20, ypos + 2 * Math.cbrt(delta), newX - step / 20, ypos + Math.cbrt(delta), newX, ypos)

                        // Last half is almost flat
                        lineTo(ctx, xpos, ypos)
                        break;
                    default:
                        // linear of others
                        ypos = currentKeyframe.pixelValue
                        lineTo(ctx, xpos, ypos)
                        break;
                }
                if (xpos > keyframeContainer.timelineScrollViewWidth) {
                    break;
                }
                beforePreviousKeyframe = previousKeyframe
                previousKeyframe = currentKeyframe
                currentKeyframe = nextKeyframe
            }
            lineTo(ctx, keyframecanvas.width, ypos)
            lineTo(ctx, keyframecanvas.width, keyframecanvas.height)
            ctx.clearRect(0,0, width, height);
            ctx.closePath()
            ctx.fill()


            // Draw CATMULL for reference

            /*ctx.beginPath()
            paths = []
            ctx.fillStyle = Qt.rgba(0.5,0,0.5, 0.5);
            for(var i = 0; i < keyframes.count; i++)
            {
                if (i + 1 < keyframes.count) {
                    if (keyframes.itemAt(i + 1).pixelPos < offset) {
                        continue;
                    }
                }
                xpos = keyframes.itemAt(i).pixelPos - offset
                var type = i > 0 ? keyframes.itemAt(i-1).frameType : keyframes.itemAt(i).frameType
                switch (type) {
                    case KeyframeType.Discrete:
                        // discrete
                        paths.push(compline.createObject(keyframecanvas, {"x": xpos, "y": ypos} ))
                        break;
                    case KeyframeType.Curve:
                    case KeyframeType.CurveSmooth:
                    {
                        // curve
                        ypos = keyframes.itemAt(i).pixelValue
                        paths.push(comp.createObject(keyframecanvas, {"x": xpos, "y": ypos} ))
                        break;
                    }
                    default:
                        // linear of others
                        ypos = keyframes.itemAt(i).pixelValue
                        paths.push(compline.createObject(keyframecanvas, {"x": xpos, "y": ypos} ))
                        break;
                }
                if (xpos > scrollView.width) {
                    break;
                }
            }
            paths.push(compline.createObject(keyframecanvas, {"x": keyframecanvas.width, "y": ypos} ))
            paths.push(compline.createObject(keyframecanvas, {"x": keyframecanvas.width, "y": keyframecanvas.height} ))
            myPath.pathElements = paths
            ctx.path = myPath;
            ctx.closePath()
            ctx.fill()
            */

        }
    }
    HoverHandler {
        id: kfViewHoverHandler
    }
}
