/*
    SPDX-FileCopyrightText: 2013-2015 Meltytech LLC
    SPDX-FileCopyrightText: 2013-2015 Dan Dennedy <dan@dennedy.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

function scrollIfNeeded() {
    if (!scrollView) return;
    var x = root.consumerPosition * timeline.scaleFactor;
    if (x > scrollView.contentX + scrollView.width - 50)
        scrollView.contentX = x - scrollView.width + 50;
    else if (x < 50)
        scrollView.contentX = 0;
    else if (x < scrollView.contentX + 50)
        scrollView.contentX = x - 50;
}

function scrollToPosIfNeeded(xpos) {
    if (!scrollView) return;
    // Was using an undefined `x` here: depending on the importing
    // component's scope that is a ReferenceError or an unrelated x.
    if (xpos > scrollView.contentX + scrollView.width - 50)
        scrollView.contentX = xpos - scrollView.width + 50;
    else if (xpos < 50)
        scrollView.contentX = 0;
    else if (xpos < scrollView.contentX + 50)
        scrollView.contentX = xpos - 50;
}

function getTrackIndexFromPos(pos) {
    if (tracksRepeater.count > 0) {
        for (var i = 0; i < tracksRepeater.count; i++) {
            var item = tracksRepeater.itemAt(i)
            if (!item) continue
            var trackY = item.y
            var trackH = item.height
            if (pos >= trackY && (pos < trackY + trackH || i == tracksRepeater.count - 1)) {
                return i
            }
        }
    }
    return -1
}

function getTrackIdFromPos(pos) {
    var index = getTrackIndexFromPos(pos);
    if (index !== -1) {
        var item = tracksRepeater.itemAt(index)
        return item ? item.trackInternalId : -1
    }
    return -1
}

function getTrackYFromId(id) {
    var result = 0
    for (var i = 0; i < trackHeaderRepeater.count; i++) {
        var header = trackHeaderRepeater.itemAt(i)
        if (!header || header.trackId === id) {
            break;
        }
        result += header.height
    }
    return result
}

function getTrackIndexFromId(id) {
    var i = 0;
    for (; i < trackHeaderRepeater.count; i++) {
        var header = trackHeaderRepeater.itemAt(i)
        if (header && header.trackId === id) {
            break;
        }
    }
    return i
}

function getTrackHeaderById(id) {
    var i = 0;
    for (; i < trackHeaderRepeater.count; i++) {
        var header = trackHeaderRepeater.itemAt(i)
        if (header && header.trackId === id) {
            return header;
        }
    }
    return 0
}

function getTrackById(id) {
    var i = 0;
    for (; i < tracksRepeater.count; i++) {
        var item = tracksRepeater.itemAt(i)
        if (item && item.trackInternalId === id) {
            return item;
        }
    }
    return 0
}

function getTrackHeightByPos(pos) {
    if (pos >= 0 && pos < tracksRepeater.count) {
        var item = tracksRepeater.itemAt(pos)
        return item ? item.height : 0
    }
    return 0
}

function getTrackYFromMltIndex(id) {
    if (id <= 0) {
        return 0
    }
    var result = - scrollView.contentY
    for (var i = 0; i < trackHeaderRepeater.count - id; i++) {
        var header = trackHeaderRepeater.itemAt(i)
        if (header) {
            result += header.height
        }
    }
    return result
}

function getTracksList() {
    var result = new Array(2);
    var aTracks = 0
    var vTracks = 0
    for (var i = 0; i < trackHeaderRepeater.count; i++) {
        var header = trackHeaderRepeater.itemAt(i)
        if (!header) {
            continue
        }
        if (header.isAudio) {
            aTracks ++;
        } else {
            vTracks ++;
        }
    }
    result[0] = aTracks;
    result[1] = vTracks;
    return result
}

function acceptDrop(xml) {
    var position = Math.round((dropTarget.x + scrollView.contentX - headerWidth) / timeline.scaleFactor)
    timeline.insertClip(currentTrack, position, xml)
    /*if (timeline.ripple)
        timeline.insert(currentTrack, position, xml)
    else
        timeline.overwrite(currentTrack, position, xml)*/
}

function trackHeight(isAudio) {
    return isAudio? Math.max(40, timeline.trackHeight) : timeline.trackHeight * 2
}

