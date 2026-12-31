/*
    SPDX-FileCopyrightText: 2003 Jason Wood <jasonwood@blueyonder.co.uk>
    SPDX-FileCopyrightText: 2010 Jean-Baptiste Mardelle <jb@kdenlive.org>

    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

/*

 Timecode calculation code for reference
 If we ever use Quicktime timecode with 50.94 Drop frame, keep in mind that there is a bug in the Quicktime code

//CONVERT A FRAME NUMBER TO DROP FRAME TIMECODE
//Code by David Heidelberger, adapted from Andrew Duncan
//Given an int called framenumber and a double called framerate
//Framerate should be 29.97, 59.94, or 23.976, otherwise the calculations will be off.

int d;
int m;

int dropFrames = round(framerate * .066666); //Number of frames to drop on the minute marks is the nearest integer to 6% of the framerate
int framesPerHour = round(framerate*60*60); //Number of frames in an hour
int framesPer24Hours = framesPerHour*24; //Number of frames in a day - timecode rolls over after 24 hours
int framesPer10Minutes = round(framerate * 60 * 10); //Number of frames per ten minutes
int framesPerMinute = round(framerate)*60)-  dropFrames; //Number of frames per minute is the round of the framerate * 60 minus the number of dropped frames

if (framenumber<0) //Negative time. Add 24 hours.
{
    framenumber=framesPer24Hours+framenumber;
}

//If framenumber is greater than 24 hrs, next operation will rollover clock
framenumber = framenumber % framesPer24Hours; //% is the modulus operator, which returns a remainder. a % b = the remainder of a/b

d = framenumber\framesPer10Minutes; // \ means integer division, which is a/b without a remainder. Some languages you could use floor(a/b)
m = framenumber % framesPer10Minutes;

if (m>1)
{
    framenumber=framenumber + (dropFrames*9*d) + dropFrames*((m-dropFrames)\framesPerMinute);
}
else
{
    framenumber = framenumber + dropFrames*9*d;
}

int frRound = round(framerate);
int frames = framenumber % frRound;
int seconds = (framenumber \ frRound) % 60;
int minutes = ((framenumber \ frRound) \ 60) % 60;
int hours = (((framenumber \ frRound) \ 60) \ 60);

------------------------------------------------------------------------------------

//CONVERT DROP FRAME TIMECODE TO A FRAME NUMBER
//Code by David Heidelberger, adapted from Andrew Duncan
//Given ints called hours, minutes, seconds, frames, and a double called framerate

int dropFrames = round(framerate*.066666); //Number of drop frames is 6% of framerate rounded to nearest integer
int timeBase = round(framerate); //We don’t need the exact framerate anymore, we just need it rounded to nearest integer

int hourFrames = timeBase*60*60; //Number of frames per hour (non-drop)
int minuteFrames = timeBase*60; //Number of frames per minute (non-drop)
int totalMinutes = (60*hours) + minutes; //Total number of minutes
int frameNumber = ((hourFrames * hours) + (minuteFrames * minutes) + (timeBase * seconds) + frames) - (dropFrames * (totalMinutes - (totalMinutes \ 10)));
return frameNumber;

*/

#include "timecode.h"

#include "kdenlive_debug.h"

Timecode::Timecode(Formats format, double framesPerSecond)
{
    setFormat(framesPerSecond, format);
}

Timecode::~Timecode() = default;

void Timecode::setFormat(double framesPerSecond, Formats format)
{
    m_displayedFramesPerSecond = qMax(1, qRound(framesPerSecond));
    // Drop-frame counting exists for 29.97 (drop 2) and 59.94 (drop 4).
    // 23.976 is non-drop at the nominal 24 count, like every other rate.
    m_dropFrameTimecode = qFuzzyCompare(framesPerSecond, 30000.0 / 1001.0) || qFuzzyCompare(framesPerSecond, 60000.0 / 1001.0);
    m_format = format;
    m_realFps = framesPerSecond;
    if (m_dropFrameTimecode) {
        m_dropFrames = round(m_realFps * .066666);     // Number of frames to drop on the minute marks is the nearest integer to 6% of the framerate
        m_framesPer10Minutes = round(m_realFps * 600); // Number of frames per ten minutes
    }
}

Timecode::Formats Timecode::format() const
{
    return m_format;
}

double Timecode::fps() const
{
    return m_realFps;
}

const QString Timecode::mask(const GenTime &t) const
{
    if (m_realFps > 100) {
        if (t < GenTime()) {
            if (m_dropFrameTimecode) {
                return QStringLiteral("#99:99:99,999");
            }
            return QStringLiteral("#99:99:99:999");
        }
        if (m_dropFrameTimecode) {
            return QStringLiteral("99:99:99,999");
        }
        return QStringLiteral("99:99:99:999");
    }
    if (t < GenTime()) {
        if (m_dropFrameTimecode) {
            return QStringLiteral("#99:99:99,99");
        }
        return QStringLiteral("#99:99:99:99");
    }
    if (m_dropFrameTimecode) {
        return QStringLiteral("99:99:99,99");
    }
    return QStringLiteral("99:99:99:99");
}

QString Timecode::reformatSeparators(QString duration) const
{
    // Only the frame separator of a full HH:MM:SS?FF label may be
    // rewritten; a shorter string (setting not yet migrated, partial
    // input) must pass through untouched instead of being mangled.
    if (duration.size() > 8 && (duration.at(8) == QLatin1Char(':') || duration.at(8) == QLatin1Char(';') || duration.at(8) == QLatin1Char(','))) {
        duration.replace(8, 1, m_dropFrameTimecode ? QLatin1Char(';') : QLatin1Char(':'));
    }
    return duration;
}

int Timecode::getFrameCount(const QString &duration) const
{
    // Parse HH:MM:SS[:;,FF] (FF optional, ';'/',' = drop-frame label,
    // '.' accepted as written by getStringTimecode). Anything else is
    // malformed and yields 0 -- the previous fixed-offset parsing
    // silently turned "1" into 90001 frames at 25 fps and accepted
    // "99:99:99:99", which matters because this also parses embedded
    // camera timecode and pasted note text, not only masked input.
    QString text = duration.trimmed();
    bool negative = false;
    if (text.startsWith(QLatin1Char('-'))) {
        negative = true;
        text = text.mid(1);
    }
    // Normalize the frame separator so a plain split works.
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char(';') || c == QLatin1Char(',') || c == QLatin1Char('.')) {
            text[i] = QLatin1Char(':');
        }
    }
    const QStringList parts = text.split(QLatin1Char(':'));
    if (parts.size() != 3 && parts.size() != 4) {
        return 0;
    }
    int fields[4] = {0, 0, 0, 0};
    for (int i = 0; i < parts.size(); ++i) {
        bool ok = false;
        fields[i] = parts.at(i).toInt(&ok);
        if (!ok || fields[i] < 0 || parts.at(i).isEmpty()) {
            return 0;
        }
    }
    const int hours = fields[0];
    const int minutes = fields[1];
    const int seconds = fields[2];
    const int frames = fields[3];
    if (minutes > 59 || seconds > 59) {
        return 0;
    }
    // Timecode labels count at the nominal (rounded) rate: a 23.976
    // label advances 24 numbers per second, 59.94 drop-frame 60.
    // Using the real rate here made format/parse disagree by up to
    // seconds per hour at fractional rates.
    const int nominal = qMax(1, m_displayedFramesPerSecond);
    int frameNumber = ((hours * 60 + minutes) * 60 + seconds) * nominal + frames;
    if (m_dropFrameTimecode) {
        const int totalMinutes = 60 * hours + minutes;
        frameNumber -= int(m_dropFrames) * (totalMinutes - totalMinutes / 10);
    }
    return negative ? -frameNumber : frameNumber;
}

QString Timecode::getDisplayTimecode(const GenTime &time, bool frameDisplay) const
{
    if (frameDisplay) {
        return QString::number((int)time.frames(m_realFps));
    }
    return getTimecode(time);
}

QString Timecode::getTimecode(const GenTime &time) const
{
    switch (m_format) {
    case HH_MM_SS_FF:
        return getTimecodeHH_MM_SS_FF(time);
        break;
    case HH_MM_SS_HH:
        return getTimecodeHH_MM_SS_HH(time);
        break;
    case Frames:
        return getTimecodeFrames(time);
        break;
    case Seconds:
        return getTimecodeSeconds(time);
        break;
    default:
        qCWarning(KDENLIVE_LOG) << "Unknown timecode format specified, defaulting to HH_MM_SS_FF" << '\n';
        return getTimecodeHH_MM_SS_FF(time);
    }
}

const QString Timecode::getDisplayTimecodeFromFrames(int frames, bool frameDisplay) const
{
    if (frameDisplay) {
        return QString::number(frames);
    }
    return getTimecodeHH_MM_SS_FF(frames);
}

const QString Timecode::getTimecodeFromFrames(int frames) const
{
    return getTimecodeHH_MM_SS_FF(frames);
}

// static
QString Timecode::getStringTimecode(int frames, const double &fps, bool showFrames)
{
    bool negative = false;
    if (frames < 0) {
        negative = true;
        frames = qAbs(frames);
    }

    // Count at the nominal rate, like the labels themselves: mixing
    // real-rate seconds with nominal-rate frame remainder produced
    // "00:01:00.29" at 29.97 and drifted at 23.976/59.94.
    const int nominal = qMax(1, qRound(fps));
    auto seconds = frames / nominal;
    int frms = frames % nominal;
    int minutes = seconds / 60;
    seconds = seconds % 60;
    int hours = minutes / 60;
    minutes = minutes % 60;
    QString text =
        showFrames ? QStringLiteral("%1:%2:%3.%4")
                         .arg(hours, 2, 10, QLatin1Char('0'))
                         .arg(minutes, 2, 10, QLatin1Char('0'))
                         .arg(seconds, 2, 10, QLatin1Char('0'))
                         .arg(frms, fps > 100 ? 3 : 2, 10, QLatin1Char('0'))
                   : QStringLiteral("%1:%2:%3").arg(hours, 2, 10, QLatin1Char('0')).arg(minutes, 2, 10, QLatin1Char('0')).arg(seconds, 2, 10, QLatin1Char('0'));
    if (negative) {
        text.prepend('-');
    }
    return text;
}

const QString Timecode::getTimecodeHH_MM_SS_FF(const GenTime &time) const
{
    if (m_dropFrameTimecode) {
        return getTimecodeDropFrame(time);
    }
    return getTimecodeHH_MM_SS_FF((int)time.frames(m_realFps));
}

const QString Timecode::getTimecodeHH_MM_SS_FF(int frames) const
{
    if (m_dropFrameTimecode) {
        return getTimecodeDropFrame(frames);
    }

    bool negative = false;
    if (frames < 0) {
        negative = true;
        frames = qAbs(frames);
    }

    // Nominal-rate counting (see getFrameCount): the real-rate
    // version emitted invalid labels such as "00:59:60:00" at 59.94
    // and did not round-trip at 23.976/119.88.
    const int nominal = qMax(1, m_displayedFramesPerSecond);
    int hours = frames / (nominal * 3600);
    frames -= hours * 3600 * nominal;
    int minutes = frames / (nominal * 60);
    frames -= minutes * 60 * nominal;
    int seconds = frames / nominal;
    frames -= seconds * nominal;
    QString text = QStringLiteral("%1:%2:%3:%4")
                       .arg(hours, 2, 10, QLatin1Char('0'))
                       .arg(minutes, 2, 10, QLatin1Char('0'))
                       .arg(seconds, 2, 10, QLatin1Char('0'))
                       .arg(frames, m_realFps > 100 ? 3 : 2, 10, QLatin1Char('0'));
    if (negative) {
        text.prepend('-');
    }
    return text;
}

const QString Timecode::getTimecodeHH_MM_SS_HH(const GenTime &time) const
{
    auto hundredths = (int)(time.seconds() * 100);

    bool negative = false;
    if (hundredths < 0) {
        negative = true;
        hundredths = qAbs(hundredths);
    }

    int seconds = hundredths / 100;
    hundredths = hundredths % 100;
    int minutes = seconds / 60;
    seconds = seconds % 60;
    int hours = minutes / 60;
    minutes = minutes % 60;

    QString text = QStringLiteral("%1:%2:%3%5%4")
                       .arg(hours, 2, 10, QLatin1Char('0'))
                       .arg(minutes, 2, 10, QLatin1Char('0'))
                       .arg(seconds, 2, 10, QLatin1Char('0'))
                       .arg(hundredths, 2, 10, QLatin1Char('0'))
                       .arg(m_dropFrameTimecode ? QLatin1Char(',') : QLatin1Char(':'));
    if (negative) {
        text.prepend('-');
    }
    return text;
}

const QString Timecode::getTimecodeFrames(const GenTime &time) const
{
    return QString::number((int)time.frames(m_realFps));
}

const QString Timecode::getTimecodeSeconds(const GenTime &time) const
{
    return QString::number(time.seconds(), 'f');
}

const QString Timecode::getTimecodeDropFrame(const GenTime &time) const
{
    return getTimecodeDropFrame((int)time.frames(m_realFps));
}

const QString Timecode::getTimecodeDropFrame(int framenumber) const
{
    // CONVERT A FRAME NUMBER TO DROP FRAME TIMECODE
    // Based on code by David Heidelberger, adapted from Andrew Duncan
    // Given an int called framenumber and a double called framerate
    // Framerate should be 29.97, 59.94, or 23.976, otherwise the calculations will be off.

    bool negative = false;
    if (framenumber < 0) {
        negative = true;
        framenumber = qAbs(framenumber);
    }

    int d = floor(framenumber / m_framesPer10Minutes);
    int m = framenumber % m_framesPer10Minutes;

    if (m > m_dropFrames) {
        // Frames per (dropped) minute: nominal*60 - drop. The old
        // round(m_realFps * 60) - drop double-subtracted the drop
        // (1796 instead of 1798 at 29.97), so labels near minute
        // boundaries parsed back 2 frames late.
        framenumber += (m_dropFrames * 9 * d) + m_dropFrames * (floor((m - m_dropFrames) / (m_displayedFramesPerSecond * 60 - m_dropFrames)));
    } else {
        framenumber += m_dropFrames * 9 * d;
    }

    int frames = framenumber % m_displayedFramesPerSecond;
    int seconds = (int)floor(framenumber / m_displayedFramesPerSecond) % 60;
    int minutes = (int)floor(floor(framenumber / m_displayedFramesPerSecond) / 60) % 60;
    int hours = floor(floor(floor(framenumber / m_displayedFramesPerSecond) / 60) / 60);

    QString text = QStringLiteral("%1:%2:%3,%4")
                       .arg(hours, 2, 10, QLatin1Char('0'))
                       .arg(minutes, 2, 10, QLatin1Char('0'))
                       .arg(seconds, 2, 10, QLatin1Char('0'))
                       .arg(frames, m_realFps > 100 ? 3 : 2, 10, QLatin1Char('0'));
    if (negative) {
        text.prepend('-');
    }
    return text;
}

QString Timecode::formatMarkerDuration(int frames, double fps)
{
    if (frames < 0) {
        frames = qAbs(frames);
    }

    const int nominal = qMax(1, qRound(fps));
    int totalSeconds = frames / nominal;
    int remainingFrames = frames % nominal;
    int minutes = totalSeconds / 60;
    int seconds = totalSeconds % 60;

    if (minutes > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(seconds, 2, 10, QLatin1Char('0'))
            .arg(remainingFrames, 2, 10, QLatin1Char('0'));
    } else {
        return QStringLiteral("%1:%2").arg(seconds, 2, 10, QLatin1Char('0')).arg(remainingFrames, 2, 10, QLatin1Char('0'));
    }
}

// static
QString Timecode::scaleTimecode(QString timecode, double sourceFps, double targetFps)
{
    if (sourceFps <= 0 || targetFps <= 0 || qFuzzyCompare(sourceFps, targetFps)) {
        // Nothing sane to scale (fps 0 used to produce INT_MIN as the
        // frame field via int(inf)); keep the label as-is.
        return timecode;
    }
    // The HH:MM:SS part of a label is wall-clock and carries over;
    // only the frame field rescales. The separator may be ':' (NDF),
    // ';' or ',' (drop-frame camera timecode) -- the old code split
    // on ':' only, so drop-frame labels were never scaled, and it
    // chopped exactly 2 chars, corrupting 3-digit frame fields
    // (>100 fps sources: "00:00:10:119" -> "00:00:10:124").
    int sep = -1;
    for (int i = timecode.size() - 1; i >= 0; --i) {
        const QChar c = timecode.at(i);
        if (c == QLatin1Char(':') || c == QLatin1Char(';') || c == QLatin1Char(',')) {
            sep = i;
            break;
        }
    }
    if (sep < 0) {
        return timecode;
    }
    bool ok = false;
    const int frames = QStringView(timecode).mid(sep + 1).toInt(&ok);
    if (!ok || frames < 0) {
        return timecode;
    }
    const int scaled = qRound(frames * (targetFps / sourceFps));
    const int width = timecode.size() - sep - 1;
    timecode = timecode.left(sep + 1) + QString::number(scaled).rightJustified(width, QLatin1Char('0'));
    return timecode;
}
