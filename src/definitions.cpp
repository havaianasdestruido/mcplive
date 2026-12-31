/*
    SPDX-FileCopyrightText: 2007 Jean-Baptiste Mardelle <jb@kdenlive.org>

SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "definitions.h"
#include <KLocalizedString>

#include <QColor>
#include <QRegularExpression>
#include <utility>

#ifdef CRASH_AUTO_TEST
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wfloat-equal"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wpedantic"
#endif

#include <rttr/registration>

#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

RTTR_REGISTRATION
{
    using namespace rttr;
    // clang-format off
    registration::enumeration<GroupType>("GroupType")(
        value("Normal", GroupType::Normal),
        value("Selection", GroupType::Selection),
        value("AVSplit", GroupType::AVSplit),
        value("Leaf", GroupType::Leaf)
        );
    registration::enumeration<PlaylistState::ClipState>("PlaylistState")(
        value("VideoOnly", PlaylistState::VideoOnly),
        value("AudioOnly", PlaylistState::AudioOnly),
        value("Disabled", PlaylistState::Disabled)
        );
    // clang-format on
}
#endif

QDebug operator<<(QDebug qd, const ItemInfo &info)
{
    qd << "ItemInfo " << &info;
    qd << "\tTrack" << info.trackId;
    qd << "\tStart pos: " << info.position;
    qd << "\tEnd pos: " << info.endPos;
    qd << "\tCrop start: " << info.cropStart;
    qd << "\tCrop duration: " << info.playTime;
    return qd.maybeSpace();
}

CommentedTime::CommentedTime()
    : m_time(GenTime(0))

{
}

CommentedTime::CommentedTime(const GenTime &time, QString comment, int markerType, const GenTime &duration)
    : m_time(time)
    , m_comment(std::move(comment))
    , m_type(markerType)
    , m_duration(duration)
{
}

CommentedTime::CommentedTime(const QString &hash, const GenTime &time)
    : m_time(time)
    , m_comment(hash.section(QLatin1Char(':'), 1))
    , m_type(hash.section(QLatin1Char(':'), 0, 0).toInt())
{
}

QString CommentedTime::comment() const
{
    return (m_comment.isEmpty() ? i18n("Marker") : m_comment);
}

GenTime CommentedTime::time() const
{
    return m_time;
}

void CommentedTime::setComment(const QString &comm)
{
    m_comment = comm;
}

void CommentedTime::setTime(const GenTime &t)
{
    m_time = t;
}

void CommentedTime::setMarkerType(int newtype)
{
    m_type = newtype;
}

QString CommentedTime::hash() const
{
    return QString::number(m_type) + QLatin1Char(':') + (m_comment.isEmpty() ? i18n("Marker") : m_comment);
}

int CommentedTime::markerType() const
{
    return m_type;
}

bool CommentedTime::operator>(const CommentedTime &op) const
{
    return m_time > op.time();
}

bool CommentedTime::operator<(const CommentedTime &op) const
{
    return m_time < op.time();
}

bool CommentedTime::operator>=(const CommentedTime &op) const
{
    return m_time >= op.time();
}

bool CommentedTime::operator<=(const CommentedTime &op) const
{
    return m_time <= op.time();
}

bool CommentedTime::operator==(const CommentedTime &op) const
{
    return m_time == op.time();
}

bool CommentedTime::operator!=(const CommentedTime &op) const
{
    return m_time != op.time();
}

const QString groupTypeToStr(GroupType t)
{
    switch (t) {
    case GroupType::Normal:
        return QStringLiteral("Normal");
    case GroupType::Selection:
        return QStringLiteral("Selection");
    case GroupType::AVSplit:
        return QStringLiteral("AVSplit");
    case GroupType::Leaf:
        return QStringLiteral("Leaf");
    }
    Q_ASSERT(false);
    return QString();
}
GroupType groupTypeFromStr(const QString &s)
{
    std::vector<GroupType> types{GroupType::Selection, GroupType::Normal, GroupType::AVSplit, GroupType::Leaf};
    for (const auto &t : types) {
        if (s == groupTypeToStr(t)) {
            return t;
        }
    }
    Q_ASSERT(false);
    return GroupType::Normal;
}

std::pair<bool, bool> stateToBool(PlaylistState::ClipState state)
{
    return {state == PlaylistState::VideoOnly, state == PlaylistState::AudioOnly};
}
PlaylistState::ClipState stateFromBool(std::pair<bool, bool> av)
{
    Q_ASSERT(!av.first || !av.second);
    if (av.first) {
        return PlaylistState::VideoOnly;
    } else if (av.second) {
        return PlaylistState::AudioOnly;
    } else {
        return PlaylistState::Disabled;
    }
}

SubtitleEvent::SubtitleEvent(const QString &eventString, const double fps, const double factor, std::pair<int, GenTime> *start)
{
    m_isDialogue = (eventString.section(":", 0, 0).trimmed() == QLatin1String("Dialogue"));
    QStringList parts = eventString.section(":", 1).split(",");
    if (parts.size() < 10) {
        // Invalid subtitle event
        return;
    }

    // parse the parts (fields other than Text are trimmed: ASS writers
    // commonly emit "Dialogue: 0, 0:00:01.00, ..." with spaces)
    bool layerOk = false;
    const int layer = parts[0].trimmed().toInt(&layerOk);
    GenTime startTime = stringtoTime(parts[1], fps, factor);
    GenTime endTime = stringtoTime(parts[2], fps, factor);
    QString styleName = parts[3].trimmed();
    QString name = parts[4].trimmed();
    int marginL = parts[5].trimmed().toInt();
    int marginR = parts[6].trimmed().toInt();
    int marginV = parts[7].trimmed().toInt();
    QString effect = parts[8].trimmed();
    QString text = "";
    for (int i = 9; i < parts.size() - 1; i++) {
        text += parts.at(i) + ',';
    }
    text += parts.at(parts.size() - 1);
    text.replace(QLatin1String("\\n"), QLatin1String("\n"));

    // check the validity. stringtoTime returns a negative sentinel for
    // malformed or out-of-range timestamps; layers above the model cap
    // (50, see SubtitleModel::setMaxLayer) can never be placed, so
    // reject here instead of letting the import raise maxLayer and
    // then drop the cue.
    if (!layerOk || layer < 0 || layer > 50 || startTime.seconds() < 0 || endTime.seconds() < 0 || endTime <= startTime) {
        // Invalid subtitle event
        return;
    }

    // m_layer = layer;
    // m_startTime = startTime;
    m_endTime = endTime;
    m_styleName = styleName;
    m_name = name;
    m_marginL = marginL;
    m_marginR = marginR;
    m_marginV = marginV;
    m_effect = effect;
    m_text = text;

    // Pass the layer and start time if needed
    if (start != nullptr) {
        start->first = layer;
        start->second = startTime;
    }
}

bool SubtitleEvent::operator==(const SubtitleEvent &op) const
{
    return m_isDialogue == op.m_isDialogue && m_endTime == op.m_endTime && m_styleName == op.m_styleName && m_name == op.m_name && m_marginL == op.m_marginL &&
           m_marginR == op.m_marginR && m_marginV == op.m_marginV && m_effect == op.m_effect && m_text == op.m_text;
}

bool SubtitleEvent::operator!=(const SubtitleEvent &op) const
{
    return m_isDialogue != op.m_isDialogue || m_endTime != op.m_endTime || m_styleName != op.m_styleName || m_name != op.m_name || m_marginL != op.m_marginL ||
           m_marginR != op.m_marginR || m_marginV != op.m_marginV || m_effect != op.m_effect || m_text != op.m_text;
}

QString SubtitleEvent::toString(int layer, GenTime start) const
{
    // This string lands in .ass files and in project XML attributes.
    // Control characters (from a fuzzed import or MCP text) would make
    // the XML unparseable on reload; commas/newlines in the fixed fields
    // would shift every following ASS field.
    const auto clean = [](QString value, bool fixedField) {
        QString out;
        out.reserve(value.size());
        for (const QChar ch : value) {
            const ushort code = ch.unicode();
            if ((code < 0x20 && ch != QLatin1Char('\t') && ch != QLatin1Char('\n')) || code == 0xfffe || code == 0xffff) {
                continue;
            }
            if (fixedField && (ch == QLatin1Char(',') || ch == QLatin1Char('\n') || ch == QLatin1Char('\r'))) {
                out += QLatin1Char(' ');
            } else {
                out += ch;
            }
        }
        return out;
    };
    QString result;

    if (this->isDialogue())
        result += QStringLiteral("Dialogue: ");
    else
        result += QStringLiteral("Comment: ");

    result += QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9,%10")
                  .arg(layer)
                  .arg(this->timeToString(start, 0))
                  .arg(this->timeToString(this->endTime(), 0))
                  .arg(clean(this->styleName(), true))
                  .arg(clean(this->name(), true))
                  .arg(this->marginL())
                  .arg(this->marginR())
                  .arg(this->marginV())
                  .arg(clean(this->effect(), true))
                  .arg(clean(this->text(), false));
    return result;
}

GenTime SubtitleEvent::stringtoTime(const QString &str, const double fps, const double factor)
{
    // Strict, non-crashing parse of [H:]MM:SS[,|.]fraction. Anything else
    // (garbage, negative, absurd magnitude, bad fps/factor) returns a
    // negative sentinel so callers drop the cue instead of aborting on
    // Q_ASSERT (debug) or silently shifting it (atoi("-00") == 0).
    // The fraction is scaled by its digit count: ",5" == ",50" == 500 ms
    // (SRT/VTT) and ".50" == 500 ms (ASS centiseconds), ".5" == 500 ms.
    const GenTime invalid(-1.0);
    if (!(fps > 0) || !(factor > 0)) {
        return invalid;
    }
    static const QRegularExpression rx(QStringLiteral(R"(^(\d+):(\d{1,2}):(\d{1,2})(?:[,.](\d+))?$|^(\d+):(\d{1,2})(?:[,.](\d+))?$)"));
    const QRegularExpressionMatch match = rx.match(str.trimmed());
    if (!match.hasMatch()) {
        return invalid;
    }
    qint64 hours = 0;
    qint64 minutes = 0;
    qint64 seconds = 0;
    QString fraction;
    if (!match.captured(1).isEmpty()) {
        hours = match.captured(1).toLongLong();
        minutes = match.captured(2).toLongLong();
        seconds = match.captured(3).toLongLong();
        fraction = match.captured(4);
    } else {
        minutes = match.captured(5).toLongLong();
        seconds = match.captured(6).toLongLong();
        fraction = match.captured(7);
    }
    if (hours > 100000 || minutes > 100000 || seconds > 100000) {
        return invalid;
    }
    qint64 milliseconds = ((hours * 60 + minutes) * 60 + seconds) * 1000;
    if (!fraction.isEmpty()) {
        // Pad/truncate to milliseconds: "5" -> 500, "50" -> 500, "1234" -> 123.
        milliseconds += QString(fraction + QStringLiteral("000")).left(3).toLongLong();
    }
    GenTime pos = GenTime(milliseconds / 1000.0) / factor;
    // Ensure times are aligned with our project's frames
    int frames = pos.frames(fps);
    return GenTime(frames, fps);
}

QString SubtitleEvent::timeToString(const GenTime &time, const int format)
{
    // Round once, in the target unit, with carry: 1.999 s must become
    // 00:00:02.00 in ASS, not the invalid 00:00:01.100 (which re-imported
    // ~0.9 s early). Negative times clamp to zero.
    const qint64 totalMs = qMax<qint64>(0, qRound64(time.ms()));
    if (format == 0) {
        const qint64 totalCs = (totalMs + 5) / 10;
        const qint64 centisecond = totalCs % 100;
        const qint64 totalSeconds = totalCs / 100;
        return QStringLiteral("%1:%2:%3.%4")
            .arg(totalSeconds / 3600, 2, 10, QLatin1Char('0'))
            .arg((totalSeconds / 60) % 60, 2, 10, QLatin1Char('0'))
            .arg(totalSeconds % 60, 2, 10, QLatin1Char('0'))
            .arg(centisecond, 2, 10, QLatin1Char('0'));
    }
    if (format == 1) {
        const qint64 totalSeconds = totalMs / 1000;
        return QStringLiteral("%1:%2:%3,%4")
            .arg(totalSeconds / 3600, 2, 10, QLatin1Char('0'))
            .arg((totalSeconds / 60) % 60, 2, 10, QLatin1Char('0'))
            .arg(totalSeconds % 60, 2, 10, QLatin1Char('0'))
            .arg(totalMs % 1000, 3, 10, QLatin1Char('0'));
    }
    return QString();
}

SubtitleStyle::SubtitleStyle(QString styleString)
{
    // A truncated/garbage Style line in a user .ass must not abort the app
    // (QStringList::at() out of range). Missing fields keep the defaults
    // declared in definitions.h; extra fields are ignored.
    QStringList parts = styleString.section(":", 1).trimmed().split(',');
    for (QString &part : parts) {
        part = part.trimmed();
    }
    while (parts.size() < 23) {
        parts.append(QString());
    }
    const auto colour = [](const QString &value, const QColor &fallback) {
        // Accept &HAABBGGRR, &HBBGGRR and short forms by left-padding.
        QString hex = value.trimmed();
        if (hex.startsWith(QLatin1String("&H"), Qt::CaseInsensitive)) {
            hex = hex.mid(2);
        }
        bool ok = false;
        const uint parsed = hex.toUInt(&ok, 16);
        if (!ok || hex.isEmpty() || hex.size() > 8) {
            return fallback;
        }
        const uint abgr = parsed;
        const int alpha = hex.size() <= 6 ? 255 : 255 - static_cast<int>((abgr >> 24) & 0xFF);
        return QColor(static_cast<int>(abgr & 0xFF), static_cast<int>((abgr >> 8) & 0xFF), static_cast<int>((abgr >> 16) & 0xFF), alpha);
    };
    if (!parts.at(1).isEmpty()) {
        // Font names come from untrusted files: a comma or line break
        // would corrupt/shift every following field when written back.
        m_fontName = parts.at(1).trimmed().left(200);
        m_fontName.remove(QLatin1Char(','));
        m_fontName.remove(QLatin1Char('\n'));
        m_fontName.remove(QLatin1Char('\r'));
        if (m_fontName.isEmpty()) {
            m_fontName = QStringLiteral("Arial");
        }
    }
    if (!parts.at(2).isEmpty()) {
        m_fontSize = parts.at(2).toDouble();
        // libass rasterizes without bound: Fontsize=9999 never finishes a
        // 720p frame (a10). 500 stays well above any real subtitle style.
        if (!(m_fontSize > 0)) {
            m_fontSize = 60;
        } else if (m_fontSize > 500) {
            m_fontSize = 500;
        }
    }
    m_primaryColour = colour(parts.at(3), m_primaryColour);
    m_secondaryColour = colour(parts.at(4), m_secondaryColour);
    m_outlineColour = colour(parts.at(5), m_outlineColour);
    m_backColour = colour(parts.at(6), m_backColour);
    m_bold = (parts.at(7) == "0" || parts.at(7).isEmpty() ? false : true);
    m_italic = (parts.at(8) == "0" || parts.at(8).isEmpty() ? false : true);
    m_underline = (parts.at(9) == "0" || parts.at(9).isEmpty() ? false : true);
    m_strikeOut = (parts.at(10) == "0" || parts.at(10).isEmpty() ? false : true);
    // Clamp numeric extremes from untrusted style strings (a17):
    // inf/1e300 scale/spacing/angle reached the renderers unchecked.
    const auto number = [&parts](int index, double fallback, double low, double high) {
        bool ok = false;
        const double value = parts.at(index).toDouble(&ok);
        return ok && qIsFinite(value) ? qBound(low, value, high) : fallback;
    };
    const auto integer = [&parts](int index, int fallback, int low, int high) {
        bool ok = false;
        const int value = parts.at(index).toInt(&ok);
        return ok ? qBound(low, value, high) : fallback;
    };
    m_scaleX = number(11, m_scaleX, 0., 1000.);
    m_scaleY = number(12, m_scaleY, 0., 1000.);
    if (!(m_scaleX > 0)) m_scaleX = 100;
    if (!(m_scaleY > 0)) m_scaleY = 100;
    m_spacing = number(13, m_spacing, -100., 100.);
    m_angle = number(14, m_angle, -3600., 3600.);
    m_borderStyle = integer(15, m_borderStyle, 0, 10);
    // Outline/Shadow=9999 hang libass the same way (a10); 50 is generous.
    m_outline = number(16, m_outline, 0., 50.);
    m_shadow = number(17, m_shadow, 0., 50.);
    if (!parts.at(18).isEmpty()) m_alignment = parts.at(18).toInt();
    if (m_alignment < 1 || m_alignment > 9) m_alignment = 2;
    m_marginL = integer(19, m_marginL, -10000, 10000);
    m_marginR = integer(20, m_marginR, -10000, 10000);
    m_marginV = integer(21, m_marginV, -10000, 10000);
    m_encoding = integer(22, m_encoding, 0, 255);
}

QString SubtitleStyle::toString(QString name) const
{
    // Color : &HAABBGGRR
    return QStringLiteral("Style: %1,%2,%3,%4,%5,%6,%7,%8,%9,%10,%11,%12,%13,%14,%15,%16,%17,%18,%19,%20,%21,%22,%23")
        .arg(name)
        .arg(m_fontName)
        .arg(m_fontSize, 0, 'f', 2)
        .arg("&H" + QStringLiteral("%1").arg(QString::number(255 - m_primaryColour.alpha(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_primaryColour.blue(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_primaryColour.green(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_primaryColour.red(), 16), 2, '0').toUpper())
        .arg("&H" + QStringLiteral("%1").arg(QString::number(255 - m_secondaryColour.alpha(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_secondaryColour.blue(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_secondaryColour.green(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_secondaryColour.red(), 16), 2, '0').toUpper())
        .arg("&H" + QStringLiteral("%1").arg(QString::number(255 - m_outlineColour.alpha(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_outlineColour.blue(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_outlineColour.green(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_outlineColour.red(), 16), 2, '0').toUpper())
        .arg("&H" + QStringLiteral("%1").arg(QString::number(255 - m_backColour.alpha(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_backColour.blue(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_backColour.green(), 16), 2, '0').toUpper() +
             QStringLiteral("%1").arg(QString::number(m_backColour.red(), 16), 2, '0').toUpper())
        .arg(m_bold ? -1 : 0)
        .arg(m_italic ? -1 : 0)
        .arg(m_underline ? -1 : 0)
        .arg(m_strikeOut ? -1 : 0)
        .arg(m_scaleX, 0, 'f', 2)
        .arg(m_scaleY, 0, 'f', 2)
        .arg(m_spacing, 0, 'f', 2)
        .arg(m_angle, 0, 'f', 2)
        .arg(m_borderStyle)
        .arg(m_outline, 0, 'f', 2)
        .arg(m_shadow, 0, 'f', 2)
        .arg(m_alignment)
        .arg(m_marginL)
        .arg(m_marginR)
        .arg(m_marginV)
        .arg(m_encoding);
}

GenTime CommentedTime::duration() const
{
    return m_duration;
}

void CommentedTime::setDuration(const GenTime &duration)
{
    m_duration = duration;
}

bool CommentedTime::hasRange() const
{
    return m_duration.seconds() > 0;
}

GenTime CommentedTime::endTime() const
{
    return m_time + m_duration;
}
