/*
    SPDX-FileCopyrightText: 2018 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

pragma ComponentBehavior: Bound

import QtQuick 2.15

import org.kde.kdenlive as K

Row {
    id: waveform
    required property var parentClip
    required property color audioColor
    required property real timeScale

    readonly property int maxWidth: 2048
    property int totalChunks: 0
    property bool usesOffset: false
    property int offset: -1

    opacity: parentClip.clipState === K.PlaylistState.Disabled ? 0.2 : 1
    anchors.fill: parent

    Timer {
        id: waveTimer
        interval: 50; running: false; repeat: false
        onTriggered: waveform.processReload()
    }

    onHeightChanged: {
        waveTimer.start()
    }

    function reload(reset) {
        if (reset === 0) {
            waveform.offset = 0
            waveform.totalChunks = 0
            waveformRepeater.model = 0
        } else if (reset === 2 && !waveform.usesOffset && waveformRepeater.count > 0) {
            // Scroll-triggered reload: a non-windowed waveform already shows
            // every chunk, so there is nothing to recompute while scrolling.
            return
        }
        waveTimer.restart()
    }

    onTimeScaleChanged: {
        // Debounce like onHeightChanged: processReload() only fixes the chunk
        // count/offset, and running it synchronously on every zoom step made
        // every visible audio clip redo that work per zoom frame. The
        // scaleFactor binding on each chunk still updates immediately.
        waveTimer.restart()
    }

    function processReload() {
        // This is needed to make the model have the correct count.
        // Model as a property expression is not working in all cases.
        if (!waveform.visible || !K.KdenliveSettings.audiothumbnails || !(waveform.width > 0)) {
            // width 0/NaN before layout made total/chunks NaN and assigned
            // a NaN Repeater model.
            return
        }
        var total = Math.ceil(waveform.width / waveform.maxWidth)
        var chunks = total
        var updatedOffset = 0
        if (chunks > 10) {
            // Having too many chunks causes major slowdowns. In this case, we use an offset and only allow up to 10 chunks
            waveform.usesOffset = true
            updatedOffset = Math.max(0, Math.floor(waveform.parentClip.scrollStart / waveform.maxWidth - 2))
            if (updatedOffset < waveform.offset || updatedOffset > (waveform.offset + 5) || total != waveform.totalChunks) {
                // Enforce repaint
                //waveformRepeater.model = 0
            } else {
                // All required audio thumbs chunks are already painted
                return
            }
            chunks = Math.min(10, total - updatedOffset)
        } else {
            waveform.usesOffset = false
            updatedOffset = 0
        }
        waveform.offset = updatedOffset
        waveform.totalChunks = total
        // model is an int count, so model.length was always undefined and the
        // model was reassigned on every reload; compare against count instead.
        if (waveformRepeater.count !== chunks) {
            waveformRepeater.model = chunks
        }
    }
    Item {
        // Placeholder item for the offset
        width: waveform.usesOffset ? waveform.offset * waveform.maxWidth : 0
        height: waveform.height
    }

    Repeater {
        id: waveformRepeater
        K.TimelineWaveform {
            required property int index
            width: waveform.maxWidth < waveform.width ? (index + waveform.offset == waveform.totalChunks - 1 ? waveform.width % waveform.maxWidth : waveform.maxWidth) : Math.round(waveform.width)
            height: waveform.height
            channels: waveform.parentClip.audioChannels
            binId: waveform.parentClip.binId
            audioStream: waveform.parentClip.audioStream
            isOpaque: true
            scaleFactor: waveform.timeScale
            format: K.KdenliveSettings.displayallchannels
            normalize: K.KdenliveSettings.normalizechannels
            speed: waveform.parentClip.speed
            // scaleFactor 0 made these Infinity, assigned to int properties
            readonly property real safeScale: Math.max(scaleFactor, 0.0001)
            property int aWaveInPoint: Math.round((waveform.parentClip.inPoint + ((index + waveform.offset) * waveform.maxWidth / safeScale)) * Math.abs(waveform.parentClip.speed))
            waveInPoint: aWaveInPoint
            waveOutPoint: aWaveInPoint + Math.round(width / safeScale * Math.abs(waveform.parentClip.speed))
            bgColorEven: waveform.parentClip.selected ? waveform.audioColor : waveform.audioColor.darker(1.5) //K.KdenliveSettings.thumbColor1.darker(5)
            bgColorOdd: waveform.parentClip.selected ? waveform.audioColor : waveform.audioColor.darker(1.5)//K.KdenliveSettings.thumbColor2.darker(5)
            fgColorEven: waveform.parentClip.selected ? K.KdenliveSettings.thumbColor1 :  K.KdenliveSettings.thumbColor1.darker(1.5)
            fgColorOdd: waveform.parentClip.selected ? K.KdenliveSettings.thumbColor2 : K.KdenliveSettings.thumbColor2.darker(1.5)
            drawChannelNames: false //(index + waveform.offset) == 0
        }
    }
}
