/*
    SPDX-FileCopyrightText: 2020 Sashmita Raghav
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "subtitlemodel.hpp"
#include "config-kdenlive.h"
#include "core.h"
#include "doc/kdenlivedoc.h"
#include "kdenlivesettings.h"
#include "macros.hpp"
#include "project/projectmanager.h"
#include "timeline2/model/groupsmodel.hpp"
#include "timeline2/model/snapmodel.hpp"
#include "timeline2/model/timelineitemmodel.hpp"

#include <KEncodingProber>
#include <KLocalizedString>
#include <KMessageBox>
#include <QFileInfo>
#include <QApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStringConverter>
#include <QTimer>
#include <limits>
#include <utility>

std::shared_ptr<TimelineItemModel> SubtitleModel::timeline() const
{
    return m_timeline;
}

SubtitleModel::SubtitleModel(std::shared_ptr<TimelineItemModel> timeline, const std::weak_ptr<SnapInterface> &snapModel, QObject *parent)
    : QAbstractListModel(parent)
    , m_timeline(timeline)
    , m_lock(QReadWriteLock::Recursive)
    , m_subtitleFilter(new Mlt::Filter(pCore->getProjectProfile(), "avfilter.subtitles"))
{
    qDebug() << "Subtitle constructor";
    // Ensure the subtitle also covers transparent zones (useful for timeline sequences)
    m_subtitleFilter->set("av.alpha", 1);
    if (m_timeline->tractor() != nullptr) {
        qDebug() << "Tractor!";
        m_subtitleFilter->set("internal_added", 237);
    }
    setup();
    connect(this, &SubtitleModel::modelChanged, this, &SubtitleModel::scheduleSubtitleFlush);

    const QUuid timelineUuid = timeline->uuid();
    int id = pCore->currentDoc()->getSequenceProperty(timelineUuid, QStringLiteral("kdenlive:activeSubtitleIndex"), QStringLiteral("0")).toInt();
    const QString subPath = pCore->currentDoc()->subTitlePath(timelineUuid, id, true);
    const QString workPath = pCore->currentDoc()->subTitlePath(timelineUuid, id, false);
    registerSnap(snapModel);

    // Load global subtitle styles
    m_globalSubtitleStyles = pCore->currentDoc()->globalSubtitleStyles(timeline->uuid());

    QFile subFile(subPath);
    if (pCore->currentDoc()->m_restoreFromBackup) {
        QString tmpWorkPath = pCore->currentDoc()->subTitlePath(timelineUuid, id, false, true);
        QFile prevSub(tmpWorkPath);
        if (prevSub.exists()) {
            if (!subFile.exists()) {
                prevSub.copy(subPath);
            }
            prevSub.copy(workPath);
        }
    } else {
        if (subFile.exists()) {
            subFile.copy(workPath);
        }
    }

    if (!QFile::exists(workPath)) {
        QFile newSub(workPath);
        if (newSub.open(QIODevice::WriteOnly)) {
            newSub.close();
            qDebug() << "MISSING SUBTITLE FILE, create tmp: " << workPath;
        } else {
            qWarning() << "Failed to create temporary subtitle file:" << workPath << newSub.errorString();
        }
    }

    // Load multiple subtitle data
    QMap<std::pair<int, QString>, QString> multiSubs = pCore->currentDoc()->multiSubtitlePath(timelineUuid);
    m_subtitlesList = multiSubs;
    if (m_subtitlesList.isEmpty()) {
        m_subtitlesList.insert({0, i18n("Subtitles")}, subPath);
    }

    parseSubtitle(workPath);
}

void SubtitleModel::setForceStyle(const QString &style)
{
    QString oldStyle = m_subtitleFilter->get("av.force_style");
    Fun redo = [this, style]() {
        m_subtitleFilter->set("av.force_style", style.toUtf8().constData());
        // Force refresh to show the new style
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun undo = [this, oldStyle]() {
        m_subtitleFilter->set("av.force_style", oldStyle.toUtf8().constData());
        // Force refresh to show the new style
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    redo();
    pCore->pushUndo(undo, redo, i18n("Edit global subtitle style"));
}

const QString SubtitleModel::getForceStyle() const
{
    const QString style = m_subtitleFilter->get("av.force_style");
    return style;
}

void SubtitleModel::setup()
{
    // We connect the signals of the abstractitemmodel to a more generic one.
    connect(this, &SubtitleModel::columnsMoved, this, &SubtitleModel::modelChanged);
    connect(this, &SubtitleModel::columnsRemoved, this, &SubtitleModel::modelChanged);
    connect(this, &SubtitleModel::columnsInserted, this, &SubtitleModel::modelChanged);
    connect(this, &SubtitleModel::rowsMoved, this, &SubtitleModel::modelChanged);
    connect(this, &SubtitleModel::modelReset, this, &SubtitleModel::modelChanged);
}

void SubtitleModel::unsetModel()
{
    m_timeline.reset();
}

QByteArray SubtitleModel::guessFileEncoding(const QString &file, bool *confidence)
{
    if (confidence != nullptr) {
        *confidence = false;
    }
    QFile textFile{file};
    if (!textFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qWarning() << "Could not open" << file;
        return "";
    }
    const QByteArray contents = textFile.readAll();
    if (contents.isEmpty()) {
        qWarning() << "Tried to guess the encoding of an empty file";
        return "";
    }

    QStringDecoder utf8Decoder(QStringDecoder::Utf8);
    utf8Decoder.decode(contents);
    if (!utf8Decoder.hasError()) {
        if (confidence != nullptr) *confidence = true;
        return QByteArray("UTF-8");
    }

    KEncodingProber prober;
    const QByteArray sample = contents.first(1024);
    auto state = prober.feed(sample);
    switch (state) {
        case KEncodingProber::ProberState::FoundIt:
            qDebug() << "Guessed subtitle file encoding to be " << prober.encoding() << ", confidence: " << prober.confidence();
            if (prober.confidence() < 0.6) {
                return QByteArray("UTF-8");
            }
            if (confidence != nullptr) *confidence = true;
            break;
        case KEncodingProber::ProberState::NotMe:
            qWarning() << "Subtitle file encoding not recognized";
            return QByteArray("UTF-8");
        case KEncodingProber::ProberState::Probing:
            qWarning() << "Subtitle file encoding indeterminate, confidence is" << prober.confidence() << ", ENCODING: " << prober.encoding();
            if (prober.confidence() < 0.5) {
                // Encoding cannot be guessed, default to UTF-8
                return QByteArray(QByteArray("UTF-8"));
            }
            break;
    }
    return prober.encoding();
}

void SubtitleModel::importSubtitle(const QString &filePath, int offset, bool externalImport, float startFramerate, float targetFramerate, const QByteArray &encoding)
{
    if (filePath.isEmpty() || isLocked()) return;
    // Extension match is case-insensitive: SUBS.SRT / MOVIE.ASS are common
    // (the MCP tool already accepted them, then this function dropped them).
    const QString lowerPath = filePath.toLower();
    const bool isAss = lowerPath.endsWith(QLatin1String(".ass"));
    const bool isSrtLike = lowerPath.endsWith(QLatin1String(".srt")) || lowerPath.endsWith(QLatin1String(".vtt")) || lowerPath.endsWith(QLatin1String(".sbv"));
    if (!isAss && !isSrtLike) {
        if (externalImport) {
            pCore->displayMessage(i18n("The selected file %1 is invalid.", filePath), ErrorMessage);
        }
        return;
    }
    Fun redo = []() { return true; };
    Fun undo = [this]() {
        Q_EMIT modelChanged();
        return true;
    };
    const ulong initialCount = m_subtitleList.size();
    // Bulk mode (a16): addSubtitle() skips its per-cue updateDuration(),
    // invalidateRange() and refreshProjectRange() while depth > 0; one
    // deferred pass below covers the whole import. The guard also
    // covers the early returns for missing/invalid files. (The depth
    // member and the addSubtitle check were already integrated; the
    // increment was in the rejected hunk, so bulk mode never engaged.)
    ++m_bulkImportDepth;
    auto bulkGuard = qScopeGuard([this, initialCount]() {
        if (--m_bulkImportDepth == 0 && m_subtitleList.size() != initialCount && m_timeline) {
            m_timeline->updateDuration();
            const QPair<int, int> range{0, qMax(1, trackDuration())};
            pCore->invalidateRange(range);
            pCore->refreshProjectRange(range);
        }
    });
    const GenTime subtitleOffset(offset, pCore->getCurrentFps());
    const double transformMult = (startFramerate > 0 && targetFramerate > 0) ? double(targetFramerate) / double(startFramerate) : 1.0;

    if (!externalImport) {
        // initialize the subtitle
        m_scriptInfo.clear();
        m_subtitleStyles.clear();
        fontSection.clear();
        m_defaultStyles.clear();
        setMaxLayer(0);

        const QSize frameSize = pCore->getCurrentFrameDisplaySize();
        const double fontSize = frameSize.height() / 18;
        const double fontMargin = frameSize.height() / 27;

        m_scriptInfo["ScriptType"] = "v4.00+";
        m_scriptInfo["PlayResX"] = QString::number(frameSize.width());
        m_scriptInfo["PlayResY"] = QString::number(frameSize.height());
        m_scriptInfo["LayoutResX"] = QString::number(frameSize.width());
        m_scriptInfo["LayoutResY"] = QString::number(frameSize.height());
        m_scriptInfo["WrapStyle"] = "0";
        m_scriptInfo["ScaledBorderAndShadow"] = "yes";
        m_scriptInfo["YCbCr Matrix"] = "None";

        m_subtitleStyles["Default"] = SubtitleStyle();
        m_subtitleStyles["Default"].setFontSize(fontSize);
        m_subtitleStyles["Default"].setMarginV(fontMargin);
    }

    QFile file(filePath);
    if (!file.exists() || !file.open(QIODevice::ReadOnly)) {
        qDebug() << " File not found " << filePath;
        if (externalImport) {
            pCore->displayMessage(i18n("The selected file %1 is invalid.", filePath), ErrorMessage);
        }
        return;
    }
    QTextStream stream(&file);
    if (const std::optional<QStringConverter::Encoding> inputEncoding = QStringConverter::encodingForName(encoding.data())) {
        stream.setEncoding(inputEncoding.value());
    }
    // else: UTF-8 (with BOM/UTF-16 BOM detection) is the QTextStream default

    if (isSrtLike) {
        // Timing lines are recognised by an anchored pattern, not by line
        // position: SRT files without index numbers, VTT cue identifiers,
        // NOTE/STYLE/REGION blocks, tabs/extra spaces around "-->" and
        // settings after the end time all parse; text lines that merely
        // contain "-->" or a clock time stay text. Lines before a timing
        // line (index, identifier, header, NOTE body) are discarded.
        static const QRegularExpression timingRx(
            QStringLiteral(R"(^(\d+:\d{1,2}(?::\d{1,2})?(?:[,.]\d+)?)\s*-->\s*(\d+:\d{1,2}(?::\d{1,2})?(?:[,.]\d+)?)(?:\s+.*)?$)"));
        static const QRegularExpression sbvRx(QStringLiteral(R"(^(\d+:\d{2}:\d{2}\.\d+),(\d+:\d{2}:\d{2}\.\d+)$)"));
        const bool isSbv = lowerPath.endsWith(QLatin1String(".sbv"));
        QString line;
        QString comment;
        GenTime startPos;
        GenTime endPos;
        bool haveTiming = false;
        bool timingValid = false;
        const auto flush = [&]() {
            if (haveTiming && timingValid && endPos > startPos && !comment.trimmed().isEmpty()) {
                addSubtitle({0, startPos + subtitleOffset}, SubtitleEvent(true, endPos + subtitleOffset, "Default", "", 0, 0, 0, "", comment), undo, redo, false);
            }
            comment.clear();
            haveTiming = false;
            timingValid = false;
        };
        while (stream.readLineInto(&line)) {
            line = line.trimmed();
            if (line.isEmpty()) {
                flush();
                continue;
            }
            const QRegularExpressionMatch match = (isSbv ? sbvRx : timingRx).match(line);
            if (match.hasMatch()) {
                flush();
                startPos = SubtitleEvent::stringtoTime(match.captured(1), pCore->getCurrentFps(), transformMult);
                endPos = SubtitleEvent::stringtoTime(match.captured(2), pCore->getCurrentFps(), transformMult);
                haveTiming = true;
                // Negative/garbage/inverted/zero-duration cues are consumed
                // (their text is swallowed) but never added or shifted.
                timingValid = startPos.seconds() >= 0 && endPos > startPos;
                continue;
            }
            if (haveTiming) {
                if (!comment.isEmpty()) {
                    comment += QLatin1Char('\n');
                }
                comment += line;
            }
            // else: index / cue identifier / WEBVTT header / NOTE / STYLE /
            // REGION body before the next timing line: discard.
        }
        flush();
    } else {
        // ASS: sections are recognised by their [Header] line wherever it
        // appears (blank lines between sections are not required), Format:
        // field order is honoured for Styles and Events, and only
        // Style:/Dialogue:/Comment: lines are parsed as such, so a garbage
        // line cannot abort the import. Text keeps its internal spacing
        // (no QString::simplified()).
        QString section;
        QStringList styleFormat;
        QStringList eventFormat;
        const QStringList canonicalStyle = {QStringLiteral("Name"), QStringLiteral("Fontname"), QStringLiteral("Fontsize"), QStringLiteral("PrimaryColour"),
                                            QStringLiteral("SecondaryColour"), QStringLiteral("OutlineColour"), QStringLiteral("BackColour"),
                                            QStringLiteral("Bold"), QStringLiteral("Italic"), QStringLiteral("Underline"), QStringLiteral("StrikeOut"),
                                            QStringLiteral("ScaleX"), QStringLiteral("ScaleY"), QStringLiteral("Spacing"), QStringLiteral("Angle"),
                                            QStringLiteral("BorderStyle"), QStringLiteral("Outline"), QStringLiteral("Shadow"), QStringLiteral("Alignment"),
                                            QStringLiteral("MarginL"), QStringLiteral("MarginR"), QStringLiteral("MarginV"), QStringLiteral("Encoding")};
        const QStringList canonicalEvent = {QStringLiteral("Layer"), QStringLiteral("Start"), QStringLiteral("End"), QStringLiteral("Style"),
                                            QStringLiteral("Name"), QStringLiteral("MarginL"), QStringLiteral("MarginR"), QStringLiteral("MarginV"),
                                            QStringLiteral("Effect"), QStringLiteral("Text")};
        // Reorder `parts` (split on commas, last field may contain commas
        // when it is the final Format field) into canonical order.
        const auto reorder = [](const QStringList &format, const QStringList &canonical, const QString &payload) {
            if (format.isEmpty() || format == canonical) {
                return payload;
            }
            QStringList parts = payload.split(QLatin1Char(','));
            if (parts.size() > format.size()) {
                // Surplus commas belong to the last declared field.
                const QString tail = parts.mid(format.size() - 1).join(QLatin1Char(','));
                parts = parts.first(format.size() - 1);
                parts.append(tail);
            }
            QStringList out;
            for (const QString &field : canonical) {
                const int ix = format.indexOf(field);
                out.append(ix >= 0 && ix < parts.size() ? parts.at(ix) : QString());
            }
            return out.join(QLatin1Char(','));
        };
        QString line;
        while (stream.readLineInto(&line)) {
            line = line.trimmed();
            if (line.isEmpty()) {
                continue;
            }
            if (line.startsWith(QLatin1Char('[')) && line.endsWith(QLatin1Char(']'))) {
                const QString header = line.mid(1, line.size() - 2).trimmed().toLower().remove(QLatin1Char(' '));
                if (header == QLatin1String("scriptinfo")) {
                    section = QStringLiteral("Script Info");
                } else if (header == QLatin1String("kdenliveextradata")) {
                    section = QStringLiteral("Kdenlive Extradata");
                } else if (header.contains(QLatin1String("styles"))) {
                    section = QStringLiteral("V4+ Styles");
                } else if (header == QLatin1String("fonts")) {
                    section = QStringLiteral("Fonts");
                    fontSection += line + QLatin1Char('\n');
                } else if (header == QLatin1String("events")) {
                    section = QStringLiteral("Events");
                } else {
                    section.clear();
                }
                continue;
            }
            if (section == QLatin1String("Script Info")) {
                const int colon = line.indexOf(QLatin1Char(':'));
                if (colon > 0 && !line.startsWith(QLatin1Char(';'))) {
                    m_scriptInfo[line.left(colon).trimmed()] = line.mid(colon + 1).trimmed();
                }
            } else if (section == QLatin1String("Kdenlive Extradata")) {
                const QStringList extraData = line.split(QLatin1Char(':'));
                if (extraData.size() > 1 && extraData.at(0).trimmed() == QLatin1String("MaxLayer")) {
                    if (extraData.at(1).toInt() > m_maxLayer) setMaxLayer(extraData.at(1).toInt());
                } else if (extraData.size() > 1 && extraData.at(0).trimmed() == QLatin1String("DefaultStyles")) {
                    m_defaultStyles = extraData.at(1).trimmed().split(QLatin1Char(','));
                    for (int i = m_defaultStyles.size(); i < m_maxLayer + 1; i++) {
                        m_defaultStyles << QStringLiteral("Default");
                    }
                }
            } else if (section == QLatin1String("V4+ Styles")) {
                if (line.startsWith(QLatin1String("Format:"))) {
                    styleFormat = line.section(QLatin1Char(':'), 1).split(QLatin1Char(','));
                    for (QString &field : styleFormat) {
                        field = field.trimmed();
                    }
                } else if (line.startsWith(QLatin1String("Style:"))) {
                    const QString payload = reorder(styleFormat, canonicalStyle, line.section(QLatin1Char(':'), 1).trimmed());
                    const QString name = payload.split(QLatin1Char(',')).value(0).trimmed();
                    if (!name.isEmpty()) {
                        m_subtitleStyles[name] = SubtitleStyle(QStringLiteral("Style: ") + payload);
                    }
                }
            } else if (section == QLatin1String("Fonts")) {
                fontSection += line + QLatin1Char('\n');
            } else if (section == QLatin1String("Events")) {
                if (line.startsWith(QLatin1String("Format:"))) {
                    eventFormat = line.section(QLatin1Char(':'), 1).split(QLatin1Char(','));
                    for (QString &field : eventFormat) {
                        field = field.trimmed();
                    }
                } else if (line.startsWith(QLatin1String("Dialogue:")) || line.startsWith(QLatin1String("Comment:"))) {
                    const QString kind = line.section(QLatin1Char(':'), 0, 0);
                    QString payload = line.section(QLatin1Char(':'), 1).trimmed();
                    payload.replace(QStringLiteral("\\N"), QStringLiteral("\n"));
                    payload = reorder(eventFormat, canonicalEvent, payload);
                    std::pair<int, GenTime> start;
                    SubtitleEvent event(kind + QStringLiteral(": ") + payload, pCore->getCurrentFps(), transformMult, &start);
                    if (event.endTime().seconds() > 0 && start.second.seconds() >= 0) {
                        if (start.first > m_maxLayer) {
                            setMaxLayer(start.first);
                        }
                        start.second += subtitleOffset;
                        event.setEndTime(event.endTime() + subtitleOffset);
                        addSubtitle(start, event, undo, redo, false);
                    } else {
                        qDebug() << "==== FOUND INVALID SUBTITLE ITEM: " << line;
                    }
                }
            }
        }
    }
    file.close();
    if (initialCount == m_subtitleList.size() && externalImport) {
        // Nothing imported
        pCore->displayMessage(i18n("The selected file %1 is invalid.", filePath), ErrorMessage);
        return;
    }
    Fun update_model = [this]() {
        Q_EMIT modelChanged();
        return true;
    };
    PUSH_LAMBDA(update_model, redo);
    update_model();
    if (externalImport) {
        pCore->pushUndo(undo, redo, i18n("Edit subtitle"));
    }
}

void SubtitleModel::parseSubtitle(const QString &workPath)
{
    qDebug() << "Parsing started for: " << workPath;
    if (!workPath.isEmpty()) {
        m_subtitleFilter->set("av.filename", workPath.toUtf8().constData());
    }
    QString filePath = m_subtitleFilter->get("av.filename");
    importSubtitle(filePath, 0, false);
    // jsontoSubtitle(toJson());
}

const QString SubtitleModel::getUrl()
{
    return m_subtitleFilter->get("av.filename");
}

bool SubtitleModel::addSubtitle(std::pair<int, GenTime> start, const SubtitleEvent &event, Fun &undo, Fun &redo, bool updateFilter)
{
    if (isLocked()) {
        return false;
    }
    int id = TimelineModel::getNextId();
    // During a bulk import the deferred pass in importSubtitle()
    // covers invalidation/refresh; on undo/redo (depth back to 0)
    // these run as before.
    Fun local_redo = [this, id, start, event, updateFilter]() {
        if (!addSubtitle(id, start, event, false, updateFilter)) {
            return false;
        }
        if (m_bulkImportDepth == 0) {
            QPair<int, int> range = {start.second.frames(pCore->getCurrentFps()), event.endTime().frames(pCore->getCurrentFps())};
            pCore->invalidateRange(range);
            pCore->refreshProjectRange(range);
        }
        return true;
    };
    Fun local_undo = [this, id, start, event, updateFilter]() {
        removeSubtitle(id, false, updateFilter);
        if (m_bulkImportDepth == 0) {
            QPair<int, int> range = {start.second.frames(pCore->getCurrentFps()), event.endTime().frames(pCore->getCurrentFps())};
            pCore->invalidateRange(range);
            pCore->refreshProjectRange(range);
        }
        return true;
    };
    // Propagate failure: callers (MCP subtitles add, ai_translate apply,
    // import) branch on this result. Returning true for a rejected cue
    // (duplicate start, locked, negative) made them report success for
    // a cue that does not exist and push an empty undo step.
    if (!local_redo()) {
        return false;
    }
    UPDATE_UNDO_REDO(local_redo, local_undo, undo, redo);
    return true;
}

bool SubtitleModel::addSubtitle(int id, std::pair<int, GenTime> start, const SubtitleEvent &event, bool temporary, bool updateFilter)
{
    const int startFrame = start.second.frames(pCore->getCurrentFps());
    const int endFrame = event.endTime().frames(pCore->getCurrentFps());
    if (startFrame < 0 || endFrame < 0 || isLocked()) {
        qDebug() << "Time error: is negative";
        return false;
    }
    if (endFrame <= startFrame) {
        // Zero/negative duration (including cues shorter than one frame
        // after rounding) can never display and breaks export ranges.
        qDebug() << "Time error: end should be after start";
        return false;
    }
    if (m_allSubtitles.count(id) > 0) {
        qDebug() << "Subtitle id already present in model";
        return false;
    }
    // Don't allow 2 subtitles at same start pos
    if (m_subtitleList.count(start) > 0) {
        qDebug() << "already present in model"
                 << "string :" << m_subtitleList[start].text() << " start time " << start.second.frames(pCore->getCurrentFps())
                 << "end time : " << m_subtitleList[start].endTime().frames(pCore->getCurrentFps());
        return false;
    }
    if (start.first > m_maxLayer) {
        qDebug() << "Layer not allowed";
        return false;
    }
    if (start.first < 0) {
        qDebug() << "negative layer";
        return false;
    }
    registerSubtitle(id, start, temporary);
    int row = getSubtitleIndex(id);
    beginInsertRows(QModelIndex(), row, row);

    m_subtitleList[start] = event;
    // Strip all leading and trailing whitespaces from the text, to e.g. avoid bogus exports with
    // leading newlines to SRT.
    m_subtitleList[start].setText(event.text().trimmed());

    endInsertRows();
    addSnapPoint(start.second);
    addSnapPoint(event.endTime()); // {layer, end}
    if (m_bulkImportDepth == 0) {
        // duration() scans every track; during a bulk import both this
        // check and the refreshes are deferred to one pass at the end.
        if (!temporary && endFrame > m_timeline->duration()) {
            m_timeline->updateDuration();
        }
        pCore->invalidateRange({startFrame, endFrame});
        pCore->refreshProjectRange({startFrame, endFrame});
    }
    if (updateFilter) {
        Q_EMIT modelChanged();
    }
    return true;
}

QHash<int, QByteArray> SubtitleModel::roleNames() const
{
    QHash<int, QByteArray> roles;
    roles[SubtitleRole] = "subtitle";
    roles[IdRole] = "id";
    roles[StartPosRole] = "startposition";
    roles[EndPosRole] = "endposition";
    roles[StartFrameRole] = "startframe";
    roles[FakeStartFrameRole] = "fakeStart";
    roles[EndFrameRole] = "endframe";
    roles[LayerRole] = "layer";
    roles[StyleNameRole] = "styleName";
    roles[NameRole] = "name";
    roles[MarginLRole] = "marginL";
    roles[MarginRRole] = "marginR";
    roles[MarginVRole] = "marginV";
    roles[EffectRole] = "effect";
    roles[IsDialogueRole] = "isDialogue";
    roles[GrabRole] = "grabbed";
    roles[SelectedRole] = "selected";
    return roles;
}

QVariant SubtitleModel::data(const QModelIndex &index, int role) const
{
    if (index.row() < 0 || index.row() >= static_cast<int>(m_subtitleList.size()) || !index.isValid()) {
        return QVariant();
    }
    const auto subInfo = getSubtitleIdFromIndex(index.row());
    const auto eventIt = m_subtitleList.find(subInfo.second);
    if (eventIt == m_subtitleList.cend()) {
        return QVariant();
    }
    const SubtitleEvent &event = eventIt->second;
    switch (role) {
    case Qt::DisplayRole:
    case Qt::EditRole:
    case SubtitleRole:
        return event.text();
    case IdRole:
        return subInfo.first;
    case LayerRole:
        return subInfo.second.first;
    case StartPosRole:
        return subInfo.second.second.seconds();
    case EndPosRole:
        return event.endTime().seconds();
    case StartFrameRole:
        return subInfo.second.second.frames(pCore->getCurrentFps());
    case EndFrameRole:
        return event.endTime().frames(pCore->getCurrentFps());
    case StyleNameRole:
        return event.styleName();
    case NameRole:
        return event.name();
    case MarginLRole:
        return event.marginL();
    case MarginRRole:
        return event.marginR();
    case MarginVRole:
        return event.marginV();
    case EffectRole:
        return event.effect();
    case IsDialogueRole:
        return event.isDialogue();
    case SelectedRole:
        return m_selected.contains(subInfo.first);
    case FakeStartFrameRole:
        return getSubtitleFakePosFromIndex(index.row());
    case GrabRole:
        return m_grabbedIds.contains(subInfo.first);
    }
    return QVariant();
}

int SubtitleModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) return 0;
    return static_cast<int>(m_subtitleList.size());
}

const QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> SubtitleModel::getAllSubtitles() const
{
    QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubtitles;
    for (const auto &subtitles : m_subtitleList) {
        allSubtitles << subtitles;
    }
    return allSubtitles;
}

SubtitleEvent SubtitleModel::getSubtitle(int layer, GenTime startpos) const
{
    // m_subtitleList is keyed by exactly this pair: a map find, not a
    // linear scan over every cue (update/remove paths call this per cue).
    const auto it = m_subtitleList.find({layer, startpos});
    return it != m_subtitleList.cend() ? it->second : SubtitleEvent();
}

std::vector<SubtitleModel::SubtitleRef> SubtitleModel::subtitleWindow(int offset, int limit) const
{
    std::vector<SubtitleRef> window;
    if (limit <= 0 || offset >= static_cast<int>(m_subtitleList.size())) {
        return window;
    }
    window.reserve(static_cast<size_t>(limit));
    auto it = m_subtitleList.cbegin();
    std::advance(it, qMax(0, offset));
    for (; it != m_subtitleList.cend() && static_cast<int>(window.size()) < limit; ++it) {
        const auto idIt = m_idByStart.find(it->first);
        window.push_back({idIt != m_idByStart.cend() ? idIt->second : -1, it->first.first, it->first.second, &it->second});
    }
    return window;
}

QString SubtitleModel::getText(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) {
        return QString();
    }
    std::pair<int, GenTime> start = m_allSubtitles.at(id);
    const auto it = m_subtitleList.find(start);
    return it == m_subtitleList.cend() ? QString() : it->second.text();
}

bool SubtitleModel::setText(int id, const QString &text)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end() || isLocked()) {
        return false;
    }
    std::pair<int, GenTime> start = m_allSubtitles.at(id);
    const auto it = m_subtitleList.find(start);
    if (it == m_subtitleList.cend()) {
        return false;
    }
    GenTime end = it->second.endTime();
    QString oldText = it->second.text();
    if (oldText == text) {
        return true;
    }
    Fun local_redo = [this, start, id, end, text]() {
        editSubtitle(id, text);
        QPair<int, int> range = {start.second.frames(pCore->getCurrentFps()), end.frames(pCore->getCurrentFps())};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    Fun local_undo = [this, start, id, end, oldText]() {
        editSubtitle(id, oldText);
        QPair<int, int> range = {start.second.frames(pCore->getCurrentFps()), end.frames(pCore->getCurrentFps())};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
    return true;
}

std::unordered_set<int> SubtitleModel::getItemsInRange(int layer, int startFrame, int endFrame) const
{
    if (isLocked()) {
        return {};
    }
    GenTime startTime(startFrame, pCore->getCurrentFps());
    GenTime endTime(endFrame, pCore->getCurrentFps());
    std::unordered_set<int> matching;
    std::vector<std::pair<int, GenTime>> positions;
    for (auto it = m_subtitleList.cbegin(); it != m_subtitleList.cend();) {
        const auto &subtitles = *it;
        if (endFrame > -1 && subtitles.first.second > endTime) {
            // Each layer is ordered by start time, so its remaining events are outside the range.
            it = m_subtitleList.upper_bound({subtitles.first.first, GenTime(std::numeric_limits<double>::max())});
            continue;
        }
        // if layer is -1, we check all layers
        if (layer != -1 && subtitles.first.first != layer) {
            // Outside range
            ++it;
            continue;
        }
        if (subtitles.first.second >= startTime || subtitles.second.endTime() > startTime) {
            // Resolve the first match immediately to preserve the access order of single-match queries.
            if (positions.empty()) {
                const int id = getIdForStartPos(subtitles.first.first, subtitles.first.second);
                if (id > -1) {
                    matching.emplace(id);
                }
            }
            positions.push_back(subtitles.first);
        }
        ++it;
    }
    if (positions.size() > 1) {
        // Positions are already sorted by layer and time. Resolve their IDs in one pass
        // instead of searching the entire ID table separately for every matching event.
        for (const auto &subtitle : m_allSubtitles) {
            if (std::binary_search(positions.cbegin(), positions.cend(), subtitle.second)) {
                matching.emplace(subtitle.first);
                if (matching.size() == positions.size()) {
                    break;
                }
            }
        }
    }
    return matching;
}

bool SubtitleModel::cutSubtitle(int layer, int position)
{
    Fun redo = []() { return true; };
    Fun undo = []() { return true; };
    if (cutSubtitle(layer, position, undo, redo) > -1) {
        pCore->pushUndo(undo, redo, i18n("Cut clip"));
        return true;
    }
    return false;
}

int SubtitleModel::cutSubtitle(int layer, int position, Fun &undo, Fun &redo, bool ignoreCutMode)
{
    if (isLocked()) {
        return -1;
    }
    GenTime pos(position, pCore->getCurrentFps());
    GenTime start = GenTime(-1);
    for (const auto &subtitles : m_subtitleList) {
        // Strictly inside: cutting at the start frame would leave a
        // zero-duration cue and a second cue at the same start position.
        if (subtitles.first.second < pos && subtitles.second.endTime() > pos && subtitles.first.first == layer) {
            start = subtitles.first.second;
            break;
        }
    }
    if (start >= GenTime()) {
        const SubtitleEvent originalEvent = m_subtitleList.at({layer, start});
        QString originalText = originalEvent.text();
        QString leftText, rightText;

        if (KdenliveSettings::subtitle_razor_mode() == RAZOR_MODE_DUPLICATE || ignoreCutMode) {
            leftText = originalText;
            rightText = originalText;
        } else if (KdenliveSettings::subtitle_razor_mode() == RAZOR_MODE_AFTER_FIRST_LINE) {
            static const QRegularExpression newlineRe("\\n");
            QRegularExpressionMatch newlineMatch = newlineRe.match(originalText);
            if (!newlineMatch.hasMatch()) {
                undo();
                return -1;
            } else {
                leftText = originalText;
                leftText.truncate(newlineMatch.capturedStart());
                rightText = originalText.right(originalText.length() - newlineMatch.capturedEnd());
            }
        } else {
            undo();
            return -1;
        }

        int subId = getIdForStartPos(layer, start);
        int duration = position - start.frames(pCore->getCurrentFps());
        bool res = requestResize(subId, duration, true, undo, redo, false);
        if (res) {
            int id = TimelineModel::getNextId();
            bool refreshMonitor = leftText != rightText;
            Fun local_redo = [this, id, layer, pos, originalEvent, subId, leftText, rightText, refreshMonitor]() {
                editSubtitle(subId, leftText);
                bool result =
                    addSubtitle(id, {layer, pos},
                                SubtitleEvent(originalEvent.isDialogue(), originalEvent.endTime(), originalEvent.styleName(), originalEvent.name(),
                                              originalEvent.marginL(), originalEvent.marginR(), originalEvent.marginV(), originalEvent.effect(), rightText));
                if (refreshMonitor) {
                    ObjectId owner(KdenliveObjectType::TimelineSubtitle, id, m_timeline->uuid());
                    pCore->invalidateItem(owner);
                    pCore->refreshProjectItem(owner);
                }
                return result;
            };
            Fun local_undo = [this, id, subId, originalText, refreshMonitor]() {
                editSubtitle(subId, originalText);
                removeSubtitle(id);
                if (refreshMonitor) {
                    ObjectId owner(KdenliveObjectType::TimelineSubtitle, subId, m_timeline->uuid());
                    pCore->invalidateItem(owner);
                    pCore->refreshProjectItem(owner);
                }
                return true;
            };
            if (local_redo()) {
                PUSH_LAMBDA(local_redo, redo);
                PUSH_LAMBDA(local_undo, undo);
                return id;
            }
        }
    }
    undo();
    return -1;
}

void SubtitleModel::registerSnap(const std::weak_ptr<SnapInterface> &snapModel)
{
    // make sure ptr is valid
    if (auto ptr = snapModel.lock()) {
        // A snap model registered twice would count every subtitle point twice
        for (const auto &registered : m_regSnaps) {
            if (registered.lock() == ptr) {
                qWarning() << "Snap model already registered for subtitles, ignoring";
                return;
            }
        }
        // ptr is valid, we store it
        m_regSnaps.push_back(snapModel);
        // we now add the already existing subtitles to the snap, like addSubtitle does
        for (const auto &subtitle : m_subtitleList) {
            ptr->addPoint(subtitle.first.second.frames(pCore->getCurrentFps()));
            ptr->addPoint(subtitle.second.endTime().frames(pCore->getCurrentFps()));
        }
    } else {
        qDebug() << "Error: added snapmodel for subtitle is null";
        Q_ASSERT(false);
    }
}

void SubtitleModel::addSnapPoint(GenTime startpos)
{
    Q_ASSERT(m_regSnaps.size() > 0);
    const int frame = startpos.frames(pCore->getCurrentFps());
    bool hasExpired = false;
    for (const auto &snapModel : m_regSnaps) {
        if (auto ptr = snapModel.lock()) {
            ptr->addPoint(frame);
        } else {
            hasExpired = true;
        }
    }
    if (hasExpired) {
        // Prune dead snap models; the common path (all alive, twice per
        // imported cue) no longer allocates a replacement vector per call.
        m_regSnaps.erase(std::remove_if(m_regSnaps.begin(), m_regSnaps.end(),
                                        [](const std::weak_ptr<SnapInterface> &snapModel) { return snapModel.expired(); }),
                         m_regSnaps.end());
    }
}

void SubtitleModel::removeSnapPoint(GenTime startpos)
{
    const int frame = startpos.frames(pCore->getCurrentFps());
    bool hasExpired = false;
    for (const auto &snapModel : m_regSnaps) {
        if (auto ptr = snapModel.lock()) {
            ptr->removePoint(frame);
        } else {
            hasExpired = true;
        }
    }
    if (hasExpired) {
        m_regSnaps.erase(std::remove_if(m_regSnaps.begin(), m_regSnaps.end(),
                                        [](const std::weak_ptr<SnapInterface> &snapModel) { return snapModel.expired(); }),
                         m_regSnaps.end());
    }
}

void SubtitleModel::editEndPos(int layer, GenTime startPos, GenTime newEndPos, bool refreshModel)
{
    qDebug() << "Changing the sub end timings in model";
    if (m_subtitleList.count({layer, startPos}) <= 0 || newEndPos <= startPos) {
        // is not present in model, or would create a zero/negative duration
        return;
    }
    m_subtitleList[{layer, startPos}].setEndTime(newEndPos);
    // Trigger update of the qml view
    int id = getIdForStartPos(layer, startPos);
    int row = getSubtitleIndex(id);
    if (row >= 0) {
        Q_EMIT dataChanged(index(row), index(row), {EndFrameRole});
    }
    if (refreshModel) {
        Q_EMIT modelChanged();
    }
    qDebug() << startPos.frames(pCore->getCurrentFps()) << m_subtitleList[{layer, startPos}].endTime().frames(pCore->getCurrentFps());
}

void SubtitleModel::switchGrab(int sid)
{
    if (m_grabbedIds.contains(sid)) {
        m_grabbedIds.removeAll(sid);
    } else {
        m_grabbedIds << sid;
    }
    int row = getSubtitleIndex(sid);
    if (row >= 0) {
        Q_EMIT dataChanged(index(row), index(row), {GrabRole});
    }
}

void SubtitleModel::clearGrab()
{
    QVector<int> grabbed = m_grabbedIds;
    m_grabbedIds.clear();
    for (int sid : grabbed) {
        int row = getSubtitleIndex(sid);
        if (row >= 0) {
            Q_EMIT dataChanged(index(row), index(row), {GrabRole});
        }
    }
}

bool SubtitleModel::isGrabbed(int id) const
{
    return m_grabbedIds.contains(id);
}

bool SubtitleModel::requestResize(int id, int size, bool right)
{
    Fun undo = []() { return true; };
    Fun redo = []() { return true; };
    bool res = requestResize(id, size, right, undo, redo, true);
    if (res) {
        pCore->pushUndo(undo, redo, i18n("Resize subtitle"));
        return true;
    } else {
        undo();
        return false;
    }
}

bool SubtitleModel::requestResize(int id, int size, bool right, Fun &undo, Fun &redo, bool logUndo)
{
    if (isLocked() || size < 1 || m_allSubtitles.count(id) == 0 || m_subtitleList.count(m_allSubtitles.at(id)) == 0) {
        return false;
    }
    std::pair<int, GenTime> startPos = m_allSubtitles.at(id);
    GenTime endPos = m_subtitleList.at(startPos).endTime();
    Fun operation = []() { return true; };
    Fun reverse = []() { return true; };
    if (right) {
        GenTime newEndPos = startPos.second + GenTime(size, pCore->getCurrentFps());
        operation = [this, id, startPos, endPos, newEndPos, logUndo]() {
            if (m_allSubtitles.count(id) == 0 || m_allSubtitles.at(id) != startPos || m_subtitleList.count(startPos) == 0) {
                return false;
            }
            m_subtitleList[startPos].setEndTime(newEndPos);
            removeSnapPoint(endPos);
            addSnapPoint(newEndPos);
            // Trigger update of the qml view
            int row = getSubtitleIndex(id);
            if (row >= 0) {
                Q_EMIT dataChanged(index(row), index(row), {EndFrameRole});
            }
            if (logUndo) {
                Q_EMIT modelChanged();
                QPair<int, int> range;
                if (endPos > newEndPos) {
                    range = {newEndPos.frames(pCore->getCurrentFps()), endPos.frames(pCore->getCurrentFps())};
                } else {
                    range = {endPos.frames(pCore->getCurrentFps()), newEndPos.frames(pCore->getCurrentFps())};
                }
                pCore->invalidateRange(range);
                pCore->refreshProjectRange(range);
            }
            return true;
        };
        reverse = [this, id, startPos, endPos, newEndPos, logUndo]() {
            if (m_allSubtitles.count(id) == 0 || m_allSubtitles.at(id) != startPos || m_subtitleList.count(startPos) == 0) {
                return false;
            }
            m_subtitleList[startPos].setEndTime(endPos);
            removeSnapPoint(newEndPos);
            addSnapPoint(endPos);
            // Trigger update of the qml view
            int row = getSubtitleIndex(id);
            if (row >= 0) {
                Q_EMIT dataChanged(index(row), index(row), {EndFrameRole});
            }
            if (logUndo) {
                Q_EMIT modelChanged();
                QPair<int, int> range;
                if (endPos > newEndPos) {
                    range = {newEndPos.frames(pCore->getCurrentFps()), endPos.frames(pCore->getCurrentFps())};
                } else {
                    range = {endPos.frames(pCore->getCurrentFps()), newEndPos.frames(pCore->getCurrentFps())};
                }
                pCore->invalidateRange(range);
                pCore->refreshProjectRange(range);
            }
            return true;
        };
    } else {
        std::pair<int, GenTime> newStartPos = {startPos.first, endPos - GenTime(size, pCore->getCurrentFps())};
        if (newStartPos.second < GenTime() || m_subtitleList.count(newStartPos) > 0) {
            // There already is another subtitle at this position, abort
            return false;
        }
        const SubtitleEvent event = m_subtitleList.at(startPos);
        operation = [this, id, startPos, newStartPos, event, logUndo]() {
            if (m_allSubtitles.count(id) == 0 || m_allSubtitles.at(id) != startPos || m_subtitleList.count(startPos) == 0 ||
                m_subtitleList.count(newStartPos) > 0) {
                return false;
            }
            m_allSubtitles[id] = newStartPos;
            m_idByStart.erase(startPos);
            m_idByStart[newStartPos] = id;
            m_subtitleList.erase(startPos);
            m_subtitleList[newStartPos] = event;
            // Trigger update of the qml view
            removeSnapPoint(startPos.second);
            addSnapPoint(newStartPos.second);
            int row = getSubtitleIndex(id);
            if (row >= 0) {
                Q_EMIT dataChanged(index(row), index(row), {StartFrameRole});
            }
            if (logUndo) {
                Q_EMIT modelChanged();
                QPair<int, int> range;
                if (startPos > newStartPos) {
                    range = {newStartPos.second.frames(pCore->getCurrentFps()), startPos.second.frames(pCore->getCurrentFps())};
                } else {
                    range = {startPos.second.frames(pCore->getCurrentFps()), newStartPos.second.frames(pCore->getCurrentFps())};
                }
                pCore->invalidateRange(range);
                pCore->refreshProjectRange(range);
            }
            return true;
        };
        reverse = [this, id, startPos, newStartPos, event, logUndo]() {
            if (m_allSubtitles.count(id) == 0 || m_allSubtitles.at(id) != newStartPos || m_subtitleList.count(newStartPos) == 0 ||
                m_subtitleList.count(startPos) > 0) {
                return false;
            }
            m_allSubtitles[id] = startPos;
            m_idByStart.erase(newStartPos);
            m_idByStart[startPos] = id;
            m_subtitleList.erase(newStartPos);
            m_subtitleList[startPos] = event;
            removeSnapPoint(newStartPos.second);
            addSnapPoint(startPos.second);
            // Trigger update of the qml view
            int row = getSubtitleIndex(id);
            if (row >= 0) {
                Q_EMIT dataChanged(index(row), index(row), {StartFrameRole});
            }
            if (logUndo) {
                Q_EMIT modelChanged();
                QPair<int, int> range;
                if (startPos > newStartPos) {
                    range = {newStartPos.second.frames(pCore->getCurrentFps()), startPos.second.frames(pCore->getCurrentFps())};
                } else {
                    range = {startPos.second.frames(pCore->getCurrentFps()), newStartPos.second.frames(pCore->getCurrentFps())};
                }
                pCore->invalidateRange(range);
                pCore->refreshProjectRange(range);
            }
            return true;
        };
    }
    if (!operation()) {
        return false;
    }
    UPDATE_UNDO_REDO(operation, reverse, undo, redo);
    return true;
}

bool SubtitleModel::editSubtitle(int id, const QString &newSubtitleText)
{
    if (isLocked()) {
        return false;
    }
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) {
        qDebug() << "No Subtitle at pos in model";
        return false;
    }
    std::pair<int, GenTime> start = m_allSubtitles.at(id);
    if (m_subtitleList.count(start) <= 0) {
        qDebug() << "No Subtitle at pos in model";
        return false;
    }

    qDebug() << "Editing existing subtitle in model";
    m_subtitleList[start].setText(newSubtitleText);
    int row = getSubtitleIndex(id);
    // TODO

    Q_EMIT dataChanged(index(row), index(row), QVector<int>() << SubtitleRole);
    Q_EMIT modelChanged();
    return true;
}

bool SubtitleModel::removeSubtitle(int id, bool temporary, bool updateFilter)
{
    qDebug() << "Deleting subtitle in model";
    if (isLocked()) {
        return false;
    }
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) {
        qDebug() << "No Subtitle at pos in model";
        return false;
    }
    std::pair<int, GenTime> start = m_allSubtitles.at(id);
    if (m_subtitleList.count(start) <= 0) {
        qDebug() << "No Subtitle at pos in model";
        return false;
    }
    GenTime end = m_subtitleList.at(start).endTime();
    int row = getSubtitleIndex(id);
    deregisterSubtitle(id, temporary);
    beginRemoveRows(QModelIndex(), row, row);
    bool lastSub = false;
    if (start == m_subtitleList.rbegin()->first) {
        // Check if this is the last subtitle
        lastSub = true;
    }
    m_subtitleList.erase(start);
    endRemoveRows();
    removeSnapPoint(start.second);
    removeSnapPoint(end);
    if (lastSub && m_timeline) {
        m_timeline->updateDuration();
    }
    QPair<int, int> range = {start.second.frames(pCore->getCurrentFps()), end.frames(pCore->getCurrentFps())};
    pCore->invalidateRange(range);
    pCore->refreshProjectRange(range);
    if (updateFilter) {
        Q_EMIT modelChanged();
    }
    return true;
}

void SubtitleModel::removeAllSubtitles()
{
    if (isLocked()) {
        return;
    }
    auto ids = m_allSubtitles;
    for (const auto &p : ids) {
        removeSubtitle(p.first);
    }
}

void SubtitleModel::requestSubtitleMove(int clipId, int newLayer, GenTime position)
{
    int oldLayer = getLayerForId(clipId);
    GenTime oldPos = getStartPosForId(clipId);
    Fun local_redo = [this, newLayer, clipId, position]() { return moveSubtitle(clipId, newLayer, position, true, true); };
    Fun local_undo = [this, oldLayer, clipId, oldPos]() { return moveSubtitle(clipId, oldLayer, oldPos, true, true); };
    bool res = local_redo();
    if (res) {
        pCore->pushUndo(local_undo, local_redo, i18n("Move subtitle"));
    }
}

bool SubtitleModel::moveSubtitle(int subId, int newLayer, GenTime newPos, bool updateModel, bool updateView)
{
    if (m_allSubtitles.count(subId) == 0 || isLocked() || newLayer < 0 || newLayer > 50 || newPos < GenTime()) {
        return false;
    }
    int oldLayer = getLayerForId(subId);
    GenTime oldPos = getStartPosForId(subId);
    if (m_subtitleList.count({oldLayer, oldPos}) <= 0 || m_subtitleList.count({newLayer, newPos}) > 0) {
        // is not present in model, or already another one at new position
        qDebug() << "==== MOVE FAILED";
        return false;
    }
    const SubtitleEvent event = m_subtitleList[{oldLayer, oldPos}];
    removeSnapPoint(oldPos);
    removeSnapPoint(event.endTime());
    GenTime duration = event.endTime() - oldPos;
    GenTime endPos = newPos + duration;
    int id = getIdForStartPos(oldLayer, oldPos);
    if (newLayer > m_maxLayer) {
        setMaxLayer(newLayer);
    }
    m_allSubtitles[id] = {newLayer, newPos};
    m_idByStart.erase({oldLayer, oldPos});
    m_idByStart[{newLayer, newPos}] = id;
    m_subtitleList.erase({oldLayer, oldPos});
    m_subtitleList[{newLayer, newPos}] = event;
    m_subtitleList[{newLayer, newPos}].setEndTime(endPos);
    addSnapPoint(newPos);
    addSnapPoint(endPos);
    setActiveSubLayer(newLayer);
    if (updateView) {
        updateSub(id, {StartFrameRole, EndFrameRole, LayerRole});
        QPair<int, int> range;
        if (oldPos < newPos) {
            range = {oldPos.frames(pCore->getCurrentFps()), endPos.frames(pCore->getCurrentFps())};
        } else {
            range = {newPos.frames(pCore->getCurrentFps()), (oldPos + duration).frames(pCore->getCurrentFps())};
        }
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
    }
    if (updateModel) {
        // Trigger update of the subtitle file
        Q_EMIT modelChanged();
        if (m_timeline && !m_subtitleList.empty() && newPos == m_subtitleList.rbegin()->first.second) {
            // Check if this is the last subtitle
            m_timeline->updateDuration();
        }
    }
    return true;
}

int SubtitleModel::getIdForStartPos(int layer, GenTime startTime) const
{
    if (layer == -1) {
        // Any layer: first entry at/after (0,startTime) with matching start.
        auto it = m_idByStart.lower_bound({0, startTime});
        return (it != m_idByStart.cend() && it->first.second == startTime) ? it->second : -1;
    }
    const auto it = m_idByStart.find({layer, startTime});
    return it != m_idByStart.cend() ? it->second : -1;
}

int SubtitleModel::getLayerForId(int id) const
{
    if (m_allSubtitles.count(id) == 0) {
        return -1;
    }
    return m_allSubtitles.at(id).first;
}

GenTime SubtitleModel::getStartPosForId(int id) const
{
    if (m_allSubtitles.count(id) == 0) {
        return GenTime();
    };
    return m_allSubtitles.at(id).second;
}

int SubtitleModel::getPreviousSub(int id) const
{
    GenTime start = getStartPosForId(id);
    int layer = getLayerForId(id);
    auto it = m_subtitleList.find({layer, start});
    if (it != m_subtitleList.cbegin() && it != m_subtitleList.cend() && std::prev(it)->first.first == layer) {
        return getIdForStartPos(layer, std::prev(it)->first.second);
    }
    return -1;
}

int SubtitleModel::getNextSub(int id) const
{
    GenTime start = getStartPosForId(id);
    int layer = getLayerForId(id);
    auto it = m_subtitleList.find({layer, start});
    if (it != m_subtitleList.cend() && std::next(it) != m_subtitleList.cend() && std::next(it)->first.first == layer) {
        return getIdForStartPos(layer, std::next(it)->first.second);
    }
    return -1;
}

void SubtitleModel::subtitleFileFromZone(int in, int out, const QString &outFile)
{
    QJsonArray list;
    double fps = pCore->getCurrentFps();
    GenTime zoneIn(in, fps);
    GenTime zoneOut(out, fps);
    for (const auto &subtitle : m_subtitleList) {
        if (!subtitle.second.isDialogue() || subtitle.second.text().trimmed().isEmpty()) {
            continue; // comments/empty cues must not embed as visible text
        }
        int layer = subtitle.first.first;
        GenTime inTime = subtitle.first.second;
        GenTime outTime = subtitle.second.endTime();
        if (outTime < zoneIn) {
            // Outside zone
            continue;
        }
        // `out` is an inclusive frame: out == 0 is a one-frame zone at
        // the start, not "no out bound" (the old zoneOut > 0 sentinel
        // embedded the whole timeline for such a section).
        if (inTime > zoneOut) {
            // Outside zone
            continue;
        }
        if (inTime < zoneIn) {
            inTime = zoneIn;
        }
        if (outTime > zoneOut) {
            outTime = zoneOut;
        }
        inTime -= zoneIn;
        outTime -= zoneIn;
        if (outTime <= inTime) {
            continue;
        }

        QJsonObject currentSubtitle;
        currentSubtitle.insert(QLatin1String("layer"), QJsonValue(layer));
        currentSubtitle.insert(QLatin1String("startPos"), QJsonValue(inTime.seconds()));
        // The dialogue string carries the end time: it must be the clamped
        // zone-relative end, not the absolute end on the timeline (embed
        // renders of a zone used to inflate every cue by the zone offset).
        SubtitleEvent zoned = subtitle.second;
        zoned.setEndTime(outTime);
        currentSubtitle.insert(QLatin1String("dialogue"), QJsonValue(zoned.toString(layer, inTime)));
        list.push_back(currentSubtitle);
    }
    saveSubtitleData(list, outFile);
}

const QJsonArray SubtitleModel::toJson()
{
    // Chronological order: m_subtitleList is (layer, start)-ordered, and
    // the SRT writer in saveSubtitleData (GUI export + render embed)
    // must emit increasing timestamps across layers.
    std::vector<std::pair<std::pair<int, GenTime>, SubtitleEvent>> sorted(m_subtitleList.begin(), m_subtitleList.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) {
        if (a.first.second != b.first.second) {
            return a.first.second < b.first.second;
        }
        return a.first.first < b.first.first;
    });
    QJsonArray list;
    for (const auto &subtitle : sorted) {
        QJsonObject currentSubtitle;
        currentSubtitle.insert(QLatin1String("layer"), QJsonValue(subtitle.first.first));
        currentSubtitle.insert(QLatin1String("startPos"), QJsonValue(subtitle.first.second.seconds()));
        currentSubtitle.insert(QLatin1String("dialogue"), QJsonValue(subtitle.second.toString(subtitle.first.first, subtitle.first.second)));
        list.push_back(currentSubtitle);
    }
    return list;
}

void SubtitleModel::copySubtitle(const QString &path, int ix, bool checkOverwrite, bool updateFilter)
{
    if (!m_timeline || path.isEmpty()) {
        return;
    }
    flushSubtitleFile();
    const QString srcPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), ix, false);
    QFile srcFile(srcPath);
    if (!srcFile.exists()) {
        qDebug() << "/// SUB FILE " << srcFile.fileName() << " NOT FOUND!!!";
        return;
    }
    if (QFileInfo(srcPath).absoluteFilePath() == QFileInfo(path).absoluteFilePath()) {
        // Saving over the work file itself: the old code deleted the
        // destination first, destroying the only copy of the cues.
        if (updateFilter && m_subtitleFilter) {
            m_subtitleFilter->set("av.filename", path.toUtf8().constData());
        }
        return;
    }
    QFile prev(path);
    if (prev.exists()) {
        if (checkOverwrite || !path.endsWith(QStringLiteral(".ass"), Qt::CaseInsensitive)) {
            if (KMessageBox::questionTwoActions(QApplication::activeWindow(), i18n("File %1 already exists.\nDo you want to overwrite it?", path), {},
                                                KStandardGuiItem::overwrite(), KStandardGuiItem::cancel()) == KMessageBox::SecondaryAction) {
                return;
            }
        }
        if (!prev.remove()) {
            qWarning() << "Could not remove existing subtitle file" << path;
            return;
        }
    }
    if (!srcFile.copy(path)) {
        qWarning() << "Could not copy subtitle file" << srcPath << "to" << path;
        return;
    }
    if (updateFilter && m_subtitleFilter) {
        m_subtitleFilter->set("av.filename", path.toUtf8().constData());
    }
}

void SubtitleModel::restoreTmpFile(int ix)
{

    QString outFile = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), ix, false);
    m_subtitleFilter->set("av.filename", outFile.toUtf8().constData());
}

void SubtitleModel::scheduleSubtitleFlush()
{
    // modelChanged used to synchronously serialize every subtitle (toJson),
    // rewrite the whole .ass file and re-attach the MLT filter on *every*
    // emission. Bulk operations (removeAllSubtitles, deleteLayer,
    // requestCreateLayer copy, undo of a layer delete) emit it once per
    // subtitle, i.e. N full O(N) rewrites. Coalesce a burst into one write
    // on the next event-loop turn; flushSubtitleFile() forces it out before
    // anything reads the file from disk.
    if (m_flushPending) {
        return;
    }
    m_flushPending = true;
    QTimer::singleShot(0, this, [this]() {
        if (!m_flushPending) {
            return;
        }
        m_flushPending = false;
        jsontoSubtitle(toJson());
        // Callers refresh the monitor synchronously after editing, i.e.
        // before this deferred write lands; repaint once with the new file.
        pCore->refreshProjectMonitorOnce();
    });
}

void SubtitleModel::flushSubtitleFile()
{
    if (!m_flushPending) {
        return;
    }
    m_flushPending = false;
    jsontoSubtitle(toJson());
}

void SubtitleModel::jsontoSubtitle(const QJsonArray &data)
{
    int ix = pCore->currentDoc()->getSequenceProperty(m_timeline->uuid(), QStringLiteral("kdenlive:activeSubtitleIndex"), QStringLiteral("0")).toInt();
    QString outFile = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), ix, false);
    QString masterFile = m_subtitleFilter->get("av.filename");
    if (masterFile.isEmpty()) {
        m_subtitleFilter->set("av.filename", outFile.toUtf8().constData());
    }
    int line = saveSubtitleData(data, outFile);
    qDebug() << "Saving subtitle filter: " << outFile;
    if (line > 0) {
        m_subtitleFilter->set("av.filename", outFile.toUtf8().constData());
        m_timeline->tractor()->attach(*m_subtitleFilter.get());
    } else if (line == 0) {
        // No cues: detach. A write error (line < 0) must not make the
        // subtitles vanish from the timeline as if they were deleted.
        m_timeline->tractor()->detach(*m_subtitleFilter.get());
    }
}

int SubtitleModel::saveSubtitleData(const QJsonArray &list, const QString &outFile)
{
    bool assFormat = outFile.endsWith(QLatin1String(".ass"), Qt::CaseInsensitive);
    if (!assFormat) {
        qDebug() << "srt/vtt/sbv file import"; // if imported file isn't .ass, it is .srt format
    }
    // This file is what the avfilter.subtitles burn-in filter reads, and
    // the monitor/render may open it at any moment. Write atomically via
    // QSaveFile so a reader never sees a truncated/partial ASS, and a
    // failed write (disk full, …) keeps the previous file instead of
    // silently replacing it with a partial one that still reports
    // success to jsontoSubtitle().
    QSaveFile outF(outFile);

    QWriteLocker locker(&m_lock);
    if (list.isEmpty() && !m_subtitleList.empty()) {
        qDebug() << "Error : Json file should be an array";
        return 0;
    }
    int line = 0;
    if (!outF.open(QIODevice::WriteOnly)) {
        Q_EMIT pCore->displayBinMessage(i18n("Could not write to subtitles file: %1", outFile), KMessageWidget::Warning);
        return -1;
    }
    QTextStream out(&outF);
    if (assFormat) {
        out << QStringLiteral("[Script Info]\n; Script generated by Kdenlive %1\n").arg(KDENLIVE_VERSION);
        for (const auto &entry : std::as_const(m_scriptInfo)) {
            out << entry.first + ": " + entry.second + '\n';
        }
        out << '\n';

        out << "[Kdenlive Extradata]\n";
        out << "MaxLayer: " + QString::number(getMaxLayer()) + '\n';
        QString defaultStyles;
        for (const auto &style : std::as_const(m_defaultStyles)) {
            defaultStyles += style + ',';
        }
        defaultStyles.chop(1);
        out << "DefaultStyles: " + defaultStyles + '\n';

        out << '\n';

        out << QStringLiteral("[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, "
                              "Italic, Underline, StrikeOut, "
                              "ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n");
        for (const auto &entry : std::as_const(m_subtitleStyles)) {
            out << entry.second.toString(entry.first) << '\n';
        }
        out << '\n';

        if (!fontSection.isEmpty()) out << "[Fonts]\n" << fontSection << '\n';

        out << QStringLiteral("[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n");
    }
    for (const auto &entry : std::as_const(list)) {
        if (!entry.isObject()) {
            qDebug() << "Warning : Skipping invalid subtitle data";
            continue;
        }
        auto entryObj = entry.toObject();
        if (!entryObj.contains(QLatin1String("startPos"))) {
            qDebug() << "Warning : Skipping invalid subtitle data (does not contain position)";
            continue;
        }
        GenTime startPos(entryObj[QLatin1String("startPos")].toDouble());
        QString dialogue = entryObj[QLatin1String("dialogue")].toString();
        // Ensure line breaks are correctly handled
        SubtitleEvent sub(dialogue, pCore->getCurrentFps());
        GenTime endPos = sub.endTime();
        if (endPos <= startPos) {
            qDebug() << "Warning : Skipping subtitle with invalid timing";
            continue;
        }
        if (!assFormat && !sub.isDialogue()) {
            // Comment cues are internal notes; SRT has no comment concept.
            continue;
        }
        line++;
        if (assFormat) {
            dialogue.replace(QLatin1Char('\n'), QStringLiteral("\\N"));
            // Format: Layer, Start, End, Style, Actor, MarginL, MarginR, MarginV, Effect, Text
            // TODO : (after adjusting the structure of m_subtitleList)
            out << dialogue << '\n';
        } else {
            QString startTimeStringSRT = SubtitleEvent::timeToString(startPos, 1);
            QString endTimeStringSRT = SubtitleEvent::timeToString(endPos, 1);
            QString text = sub.text().trimmed();
            // A blank line inside the text would split the cue on re-import.
            text.replace(QRegularExpression(QStringLiteral("\n[ \t]*\n+")), QStringLiteral("\n"));
            out << line << "\n" << startTimeStringSRT << " --> " << endTimeStringSRT << "\n" << text << "\n" << '\n';
            qDebug() << sub.text() << '\n';
        }
    }
    out.flush();
    if (out.status() != QTextStream::Ok || !outF.commit()) {
        qWarning() << "Could not write subtitles file:" << outFile << outF.errorString();
        Q_EMIT pCore->displayBinMessage(i18n("Could not write to subtitles file: %1", outFile), KMessageWidget::Warning);
        return -1;
    }
    return line;
}

void SubtitleModel::updateSub(int id, const QVector<int> &roles)
{
    int row = getSubtitleIndex(id);
    if (row < 0) {
        return;
    }
    Q_EMIT dataChanged(index(row), index(row), roles);
}

void SubtitleModel::updateSub(int startRow, int endRow, const QVector<int> &roles)
{
    Q_EMIT dataChanged(index(startRow), index(endRow), roles);
}

int SubtitleModel::getRowForId(int id) const
{
    return getSubtitleIndex(id);
}

int SubtitleModel::getSubtitlePlaytime(int id) const
{
    const auto it = m_allSubtitles.find(id);
    if (it == m_allSubtitles.cend()) {
        return 0;
    }
    const auto eventIt = m_subtitleList.find(it->second);
    if (eventIt == m_subtitleList.cend()) {
        return 0;
    }
    return eventIt->second.endTime().frames(pCore->getCurrentFps()) - it->second.second.frames(pCore->getCurrentFps());
}

GenTime SubtitleModel::getSubtitlePosition(int sid) const
{
    const auto it = m_allSubtitles.find(sid);
    return it == m_allSubtitles.cend() ? GenTime() : it->second.second;
}

int SubtitleModel::getSubtitleFakePosition(int sid) const
{
    int ix = getSubtitleIndex(sid);
    return getSubtitleFakePosFromIndex(ix);
}

int SubtitleModel::getSubtitleEnd(int id) const
{
    const auto it = m_allSubtitles.find(id);
    if (it == m_allSubtitles.cend()) {
        return 0;
    }
    const auto eventIt = m_subtitleList.find(it->second);
    return eventIt == m_subtitleList.cend() ? 0 : eventIt->second.endTime().frames(pCore->getCurrentFps());
}

QPair<int, int> SubtitleModel::getInOut(int sid) const
{
    const auto it = m_allSubtitles.find(sid);
    if (it == m_allSubtitles.cend()) {
        return {0, 0};
    }
    const auto eventIt = m_subtitleList.find(it->second);
    const int startFrame = it->second.second.frames(pCore->getCurrentFps());
    return {startFrame, eventIt == m_subtitleList.cend() ? startFrame : eventIt->second.endTime().frames(pCore->getCurrentFps())};
}

void SubtitleModel::setSelected(int id, bool select)
{
    if (isLocked()) {
        return;
    }
    if (select) {
        if (!m_selected.contains(id)) {
            m_selected << id;
        }
    } else {
        m_selected.removeAll(id);
    }
    updateSub(id, {SelectedRole});
}

bool SubtitleModel::isSelected(int id) const
{
    return m_selected.contains(id);
}

int SubtitleModel::trackDuration() const
{
    // m_subtitleList is ordered by (layer, start), so rbegin() is the
    // last cue of the highest layer, not the latest-ending cue.
    int duration = 0;
    for (const auto &subtitle : m_subtitleList) {
        duration = qMax(duration, subtitle.second.endTime().frames(pCore->getCurrentFps()));
    }
    return duration;
}

void SubtitleModel::switchDisabled()
{
    m_subtitleFilter->set("disable", 1 - m_subtitleFilter->get_int("disable"));
}

void SubtitleModel::switchLocked()
{
    bool isLocked = m_subtitleFilter->get_int("kdenlive:locked") == 1;
    m_subtitleFilter->set("kdenlive:locked", isLocked ? 0 : 1);

    // En/disable snapping on lock
    /*std::vector<std::weak_ptr<SnapInterface>> validSnapModels;
    for (const auto &snapModel : m_regSnaps) {
        if (auto ptr = snapModel.lock()) {
            validSnapModels.push_back(snapModel);
            if (isLocked) {
                for (const auto &subtitle : m_subtitleList) {
                    ptr->addPoint(subtitle.first.frames(pCore->getCurrentFps()));
                    ptr->addPoint(subtitle.second.second.frames(pCore->getCurrentFps()));
                }
            } else {
                for (const auto &subtitle : m_subtitleList) {
                    ptr->removePoint(subtitle.first.frames(pCore->getCurrentFps()));
                    ptr->removePoint(subtitle.second.second.frames(pCore->getCurrentFps()));
                }
            }
        }
    }
    // Update the list of snapModel known to be valid
    std::swap(m_regSnaps, validSnapModels);
    if (!isLocked) {
        // Clear selection
        while (!m_selected.isEmpty()) {
            int id = m_selected.takeFirst();
            updateSub(id, {SelectedRole});
        }
    }*/
}

bool SubtitleModel::isDisabled() const
{
    return m_subtitleFilter->get_int("disable") == 1;
}

bool SubtitleModel::isLocked() const
{
    return m_subtitleFilter->get_int("kdenlive:locked") == 1;
}

void SubtitleModel::loadProperties(const QMap<QString, QString> &subProperties)
{
    if (subProperties.isEmpty()) {
        if (m_subtitleFilter->property_exists("av.force_style")) {
            const QString style = m_subtitleFilter->get("av.force_style");
            Q_EMIT updateSubtitleStyle(style);
        } else {
            Q_EMIT updateSubtitleStyle(QString());
        }
        return;
    }
    QMap<QString, QString>::const_iterator i = subProperties.constBegin();
    while (i != subProperties.constEnd()) {
        if (!i.value().isEmpty()) {
            m_subtitleFilter->set(i.key().toUtf8().constData(), i.value().toUtf8().constData());
        }
        ++i;
    }
    if (subProperties.contains(QLatin1String("av.force_style"))) {
        Q_EMIT updateSubtitleStyle(subProperties.value(QLatin1String("av.force_style")));
    } else {
        Q_EMIT updateSubtitleStyle(QString());
    }
    qDebug() << "::::: LOADED SUB PROPS " << subProperties;
}

void SubtitleModel::allSnaps(std::vector<int> &snaps)
{
    for (const auto &subtitle : m_subtitleList) {
        snaps.push_back(subtitle.first.second.frames(pCore->getCurrentFps()));
        snaps.push_back(subtitle.second.endTime().frames(pCore->getCurrentFps()));
    }
}

QDomElement SubtitleModel::toXml(int sid, QDomDocument &document)
{
    const auto idIt = m_allSubtitles.find(sid);
    if (idIt == m_allSubtitles.cend() || m_subtitleList.count(idIt->second) == 0) {
        return QDomElement();
    }
    std::pair<int, GenTime> startPos = idIt->second;
    GenTime endPos = m_subtitleList.at(startPos).endTime();
    QDomElement container = document.createElement(QStringLiteral("subtitle"));
    container.setAttribute(QStringLiteral("layer"), startPos.first);
    container.setAttribute(QStringLiteral("in"), startPos.second.frames(pCore->getCurrentFps()));
    container.setAttribute(QStringLiteral("out"), endPos.frames(pCore->getCurrentFps()));
    container.setAttribute(QStringLiteral("event_text"), m_subtitleList.at(startPos).toString(startPos.first, startPos.second));
    return container;
}

bool SubtitleModel::isBlankAt(int layer, int pos) const
{
    GenTime matchPos(pos, pCore->getCurrentFps());
    for (const auto &subtitles : m_subtitleList) {
        // if layer is -1, we check all layers
        if (layer == -1 || subtitles.first.first == layer) {
            if (subtitles.first.second > matchPos) {
                continue;
            }
            if (subtitles.second.endTime() > matchPos) {
                return false;
            }
        }
    }
    return true;
}

int SubtitleModel::getBlankEnd(int layer, int pos) const
{
    GenTime matchPos(pos, pCore->getCurrentFps());
    bool found = false;
    GenTime min;
    for (const auto &subtitles : m_subtitleList) {
        // if layer is -1, we check all layers
        if ((layer == -1 || subtitles.first.first == layer) && subtitles.first.second > matchPos && (min == GenTime() || subtitles.first.second < min)) {
            min = subtitles.first.second;
            found = true;
        }
    }
    return found ? min.frames(pCore->getCurrentFps()) : 0;
}

int SubtitleModel::getBlankSizeAtPos(int layer, int frame) const
{
    if (!isBlankAt(layer, frame)) {
        return 0;
    }
    int bkStart = getBlankStart(layer, frame);
    int bkEnd = getBlankEnd(layer, frame);
    if (bkEnd == 0) {
        // No following cue: the blank runs to (at least) the queried frame.
        // Returning 0 - bkStart gave a negative size that spacer math used
        // as a real distance.
        return qMax(0, frame + 1 - bkStart);
    }
    return qMax(0, bkEnd - bkStart);
}

int SubtitleModel::getBlankStart(int layer, int pos) const
{
    GenTime matchPos(pos, pCore->getCurrentFps());
    bool found = false;
    GenTime min;
    for (const auto &subtitles : m_subtitleList) {
        // if layer is -1, we check all layers
        if ((layer == -1 || subtitles.first.first == layer) && subtitles.second.endTime() <= matchPos &&
            (min == GenTime() || subtitles.second.endTime() > min)) {
            min = subtitles.second.endTime();
            found = true;
        }
    }
    return found ? min.frames(pCore->getCurrentFps()) : 0;
}

int SubtitleModel::getNextBlankStart(int layer, int pos) const
{
    while (!isBlankAt(layer, pos)) {
        std::unordered_set<int> matches = getItemsInRange(layer, pos, pos);
        if (matches.size() == 0) {
            if (isBlankAt(layer, pos)) {
                break;
            } else {
                // We are at the end of the track, abort
                return -1;
            }
        } else {
            int nextPos = pos;
            for (int id : matches) {
                nextPos = qMax(nextPos, getSubtitleEnd(id));
            }
            // A cue ending between frames reports end == pos while still
            // covering it; guarantee progress instead of looping forever.
            pos = qMax(nextPos, pos + 1);
        }
    }
    return getBlankStart(layer, pos);
}

void SubtitleModel::editSubtitle(int id, const QString &newText, const QString &oldText)
{
    qDebug() << "Editing existing subtitle :" << id;
    if (oldText == newText || !hasSubtitle(id)) {
        return;
    }
    Fun local_redo = [this, id, newText]() {
        if (!hasSubtitle(id)) {
            return false;
        }
        editSubtitle(id, newText);
        QPair<int, int> range = getInOut(id);
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    Fun local_undo = [this, id, oldText]() {
        if (!hasSubtitle(id)) {
            return false;
        }
        editSubtitle(id, oldText);
        QPair<int, int> range = getInOut(id);
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

void SubtitleModel::resizeSubtitle(int layer, int startFrame, int endFrame, int oldEndFrame, bool refreshModel)
{
    if (endFrame <= startFrame || oldEndFrame <= startFrame ||
        getIdForStartPos(layer, GenTime(startFrame, pCore->getCurrentFps())) < 0) {
        return;
    }
    qDebug() << "Editing existing subtitle in controller at:" << startFrame;
    int max = qMax(endFrame, oldEndFrame);
    Fun local_redo = [this, layer, startFrame, endFrame, max, refreshModel]() {
        editEndPos(layer, GenTime(startFrame, pCore->getCurrentFps()), GenTime(endFrame, pCore->getCurrentFps()), refreshModel);
        QPair<int, int> range = {startFrame, max};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    Fun local_undo = [this, layer, startFrame, oldEndFrame, max, refreshModel]() {
        editEndPos(layer, GenTime(startFrame, pCore->getCurrentFps()), GenTime(oldEndFrame, pCore->getCurrentFps()), refreshModel);
        QPair<int, int> range = {startFrame, max};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    local_redo();
    if (refreshModel) {
        pCore->pushUndo(local_undo, local_redo, i18n("Resize subtitle"));
    }
}

void SubtitleModel::addSubtitle(int startframe, int layer, QString text)
{
    if (startframe == -1) {
        startframe = pCore->getMonitorPosition();
    }
    if (startframe < 0 || layer < 0 || layer > 50) {
        return;
    }
    int endframe = startframe + qMax(1, pCore->getDurationFromString(KdenliveSettings::subtitle_duration()));
    int id = TimelineModel::getNextId();
    if (text.isEmpty()) {
        text = i18n("Add Text");
    }
    Fun local_redo = [this, layer, id, startframe, endframe, text]() {
        if (addSubtitle(id, {layer, GenTime(startframe, pCore->getCurrentFps())},
                        SubtitleEvent(true, GenTime(endframe, pCore->getCurrentFps()), getLayerDefaultStyle(layer), "", 0, 0, 0, "", text))) {
            QPair<int, int> range = {startframe, endframe};
            pCore->invalidateRange(range);
            pCore->refreshProjectRange(range);

            int index = positionForIndex(id);
            if (index > -1) {
                m_timeline->requestAddToSelection(id, true);
                Q_EMIT m_timeline->highlightSub(index);
            }
            return true;
        }
        return false;
    };
    if (local_redo()) {
        Fun local_undo = [this, id, startframe, endframe]() {
            removeSubtitle(id);
            QPair<int, int> range = {startframe, endframe};
            pCore->invalidateRange(range);
            pCore->refreshProjectRange(range);
            return true;
        };
        pCore->pushUndo(local_undo, local_redo, i18n("Add subtitle"));
    }
}

void SubtitleModel::doCutSubtitle(int id, int cursorPos)
{
    if (!m_timeline || !hasSubtitle(id)) {
        return;
    }
    // Cut subtitle at edit position
    int timelinePos = pCore->getMonitorPosition();
    GenTime position(timelinePos, pCore->getCurrentFps());
    GenTime start = getStartPosForId(id);
    int layer = getLayerForId(id);
    SubtitleEvent event = getSubtitle(layer, start);
    if (position > start && position < event.endTime()) {
        QString originalText = event.text();
        cursorPos = qBound(0, cursorPos, int(originalText.length()));
        if (cursorPos > 0 && cursorPos < originalText.length() && originalText.at(cursorPos - 1).isHighSurrogate() &&
            originalText.at(cursorPos).isLowSurrogate()) {
            // Never split a surrogate pair across the two cues.
            --cursorPos;
        }
        QString firstText = originalText;
        QString secondText = originalText.right(originalText.length() - cursorPos);
        firstText.truncate(cursorPos);
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        int newId = cutSubtitle(layer, timelinePos, undo, redo, true);
        if (newId > -1) {
            Fun local_redo = [this, id, newId, firstText, secondText]() {
                editSubtitle(id, firstText);
                editSubtitle(newId, secondText);
                ObjectId owner(KdenliveObjectType::TimelineSubtitle, newId, m_timeline->uuid());
                pCore->invalidateItem(owner);
                pCore->refreshProjectItem(owner);
                return true;
            };
            Fun local_undo = [this, id, originalText]() {
                editSubtitle(id, originalText);
                ObjectId owner(KdenliveObjectType::TimelineSubtitle, id, m_timeline->uuid());
                pCore->invalidateItem(owner);
                pCore->refreshProjectItem(owner);
                return true;
            };
            local_redo();
            PUSH_LAMBDA(local_redo, redo);
            PUSH_LAMBDA(local_undo, undo);
            pCore->pushUndo(undo, redo, i18n("Cut clip"));
        }
    }
}

void SubtitleModel::deleteSubtitle(int layer, int startframe, int endframe, const QString &text)
{
    Q_UNUSED(text);
    const GenTime startPos(startframe, pCore->getCurrentFps());
    int id = getIdForStartPos(layer, startPos);
    if (id < 0 || m_subtitleList.count({layer, startPos}) == 0) {
        return;
    }
    // Capture the whole event so undo restores style/name/margins/effect,
    // not a hardcoded Default cue.
    const SubtitleEvent event = m_subtitleList.at({layer, startPos});
    Fun local_redo = [this, id, startframe, endframe]() {
        if (!removeSubtitle(id)) {
            return false;
        }
        QPair<int, int> range = {startframe, endframe};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    Fun local_undo = [this, layer, id, startframe, endframe, event]() {
        if (!addSubtitle(id, {layer, GenTime(startframe, pCore->getCurrentFps())}, event)) {
            return false;
        }
        QPair<int, int> range = {startframe, endframe};
        pCore->invalidateRange(range);
        pCore->refreshProjectRange(range);
        return true;
    };
    if (local_redo()) {
        pCore->pushUndo(local_undo, local_redo, i18n("Delete subtitle"));
    }
}

QMap<std::pair<int, QString>, QString> SubtitleModel::getSubtitlesList() const
{
    return m_subtitlesList;
}

void SubtitleModel::setSubtitlesList(QMap<std::pair<int, QString>, QString> list)
{
    m_subtitlesList = list;
}

void SubtitleModel::updateModelName(int ix, const QString &name)
{
    QMapIterator<std::pair<int, QString>, QString> i(m_subtitlesList);
    std::pair<int, QString> oldSub = {-1, QString()};
    QString path;
    while (i.hasNext()) {
        i.next();
        if (i.key().first == ix) {
            // match
            oldSub = i.key();
            path = i.value();
            break;
        }
    }
    const QString trimmedName = name.trimmed();
    if (oldSub.first > -1 && !trimmedName.isEmpty()) {
        bool duplicate = false;
        for (auto it = m_subtitlesList.cbegin(); it != m_subtitlesList.cend(); ++it) {
            duplicate = duplicate || (it.key().first != oldSub.first && it.key().second == trimmedName);
        }
        if (!duplicate) {
            int ix = oldSub.first;
            m_subtitlesList.remove(oldSub);
            m_subtitlesList.insert({ix, trimmedName}, path);
        }
    } else {
        qDebug() << "COULD NOT FIND SUBTITLE TO EDIT, CNT:" << m_subtitlesList.size();
    }
    if (m_timeline) {
        Q_EMIT m_timeline->subtitlesListChanged();
    }
}

int SubtitleModel::getMaxLayer() const
{
    return m_maxLayer;
}

void SubtitleModel::requestDeleteLayer(int layer)
{
    if (isLocked() || layer < 0 || layer > getMaxLayer()) {
        return;
    }
    const int oldMaxLayer = getMaxLayer();
    const QString oldDefaultStyle = getLayerDefaultStyle(layer);
    std::map<std::pair<int, GenTime>, SubtitleEvent> oldSubtitles;
    for (auto it = m_subtitleList.begin(); it != m_subtitleList.end(); ++it) {
        if (it->first.first == layer) {
            oldSubtitles[it->first] = it->second;
        }
    }

    std::map<std::pair<int, GenTime>, int> oldIds;
    for (const auto &sub : oldSubtitles) {
        oldIds[sub.first] = getIdForStartPos(sub.first.first, sub.first.second);
    }

    Fun redo = [this, layer]() {
        deleteLayer(layer);
        return true;
    };

    Fun undo = [this, layer, oldMaxLayer, oldDefaultStyle, oldSubtitles, oldIds]() {
        if (oldMaxLayer > 0) {
            createLayer(layer);
        }
        setLayerDefaultStyle(layer, oldDefaultStyle);
        // Re-add all subtitles
        for (const auto &sub : oldSubtitles) {
            addSubtitle(oldIds.at(sub.first), sub.first, sub.second);
        }
        Q_EMIT modelChanged();
        return true;
    };

    redo();
    pCore->pushUndo(undo, redo, i18n("Delete subtitle layer"));
}
void SubtitleModel::requestCreateLayer(int copiedLayer, int position)
{
    if (isLocked() || getMaxLayer() >= 50 || copiedLayer > getMaxLayer()) {
        return;
    }
    if (position < 0) {
        position = getMaxLayer() + 1;
    }
    if (position > getMaxLayer() + 1) {
        return;
    }
    // Capture copied cues before creating the layer: inserting a layer at or
    // before copiedLayer shifts its cues up, so reading them afterwards
    // would copy the wrong layer.
    std::map<std::pair<int, GenTime>, SubtitleEvent> copied;
    QString copiedDefaultStyle;
    if (copiedLayer >= 0) {
        copiedDefaultStyle = getLayerDefaultStyle(copiedLayer);
        for (const auto &sub : m_subtitleList) {
            if (sub.first.first == copiedLayer) {
                copied[sub.first] = sub.second;
            }
        }
    }

    Fun undo = [this, position]() {
        deleteLayer(position);
        return true;
    };

    Fun redo = [this, position, copiedDefaultStyle]() {
        createLayer(position);
        if (!copiedDefaultStyle.isEmpty()) {
            setLayerDefaultStyle(position, copiedDefaultStyle);
        }
        return true;
    };

    redo();
    for (const auto &sub : copied) {
        addSubtitle({position, sub.first.second}, sub.second, undo, redo);
    }
    pCore->pushUndo(undo, redo, i18n("Create subtitle layer"));
}

void SubtitleModel::deleteLayer(int layer)
{
    if (isLocked() || layer < 0 || layer > getMaxLayer()) {
        return;
    }
    // Delete all subtitles on this layer, and make the subtitles behind it move up
    auto subs = m_allSubtitles;
    for (const auto &sub : subs) {
        if (sub.second.first == layer) {
            removeSubtitle(sub.first);
        }
    }
    // Empty each layer before moving subtitles from the next one into it.
    for (int sourceLayer = layer + 1; sourceLayer <= getMaxLayer(); ++sourceLayer) {
        for (const auto &sub : subs) {
            if (sub.second.first == sourceLayer) {
                moveSubtitle(sub.first, sourceLayer - 1, sub.second.second, false, true);
            }
        }
    }

    if (getMaxLayer() == 0) {
        // Always keep one (now empty) layer; maxLayer must never go negative.
        if (!m_defaultStyles.isEmpty()) {
            m_defaultStyles[0] = QStringLiteral("Default");
        }
        setActiveSubLayer(0);
    } else {
        // Default styles are per-layer: shift them with the cues, otherwise
        // the layer that moved into this slot inherits the deleted style.
        if (layer < m_defaultStyles.size()) {
            m_defaultStyles.removeAt(layer);
        }
        setMaxLayer(getMaxLayer() - 1);
        if (m_activeSubLayer > layer) {
            setActiveSubLayer(m_activeSubLayer - 1);
        } else if (m_activeSubLayer > getMaxLayer()) {
            setActiveSubLayer(getMaxLayer());
        }
    }
    Q_EMIT modelChanged();
    return;
}

void SubtitleModel::createLayer(int position)
{
    if (isLocked() || position < 0 || position > getMaxLayer() + 1 || getMaxLayer() >= 50) {
        return;
    }
    setMaxLayer(getMaxLayer() + 1);
    // Insert a default-style slot for the new layer, shifting the others
    // with their cues (setMaxLayer padded the list to the new size).
    if (position < m_defaultStyles.size()) {
        m_defaultStyles.insert(position, QStringLiteral("Default"));
        m_defaultStyles.removeLast();
    }
    if (m_activeSubLayer >= position) {
        setActiveSubLayer(m_activeSubLayer + 1);
    }
    // Move all following subtitles the new layer
    // Prevent subtitles from failing to move when there is a subtitle at the same position on the next layer.
    for (int layer = getMaxLayer() - 1; layer >= position; layer--) {
        auto subs = m_allSubtitles;
        for (const auto &sub : subs) {
            if (sub.second.first == layer) {
                moveSubtitle(sub.first, sub.second.first + 1, sub.second.second, false, true);
            }
        }
    }
    Q_EMIT modelChanged();
    return;
}

void SubtitleModel::reload()
{
    int currentIx = pCore->currentDoc()->getSequenceProperty(m_timeline->uuid(), QStringLiteral("kdenlive:activeSubtitleIndex"), QStringLiteral("0")).toInt();
    activateSubtitle(currentIx);
}

const std::map<QString, SubtitleStyle> &SubtitleModel::getAllSubtitleStyles(bool global) const
{
    if (global) {
        return m_globalSubtitleStyles;
    } else {
        return m_subtitleStyles;
    }
}

const SubtitleStyle &SubtitleModel::getSubtitleStyle(const QString &name, bool global) const
{
    const auto &styles = global ? m_globalSubtitleStyles : m_subtitleStyles;
    const auto it = styles.find(name);
    if (it != styles.end()) {
        return it->second;
    }
    static const SubtitleStyle fallback;
    return fallback;
}

void SubtitleModel::setSubtitleStyle(const QString &name, const SubtitleStyle &style, bool global)
{
    if (global) {
        m_globalSubtitleStyles[name] = style;
    } else {
        m_subtitleStyles[name] = style;
        Q_EMIT modelChanged();
    }
}

void SubtitleModel::renameSubtitleStyle(const QString &oldName, const QString &newName, const SubtitleStyle &style, bool global)
{
    if (newName.isEmpty() || newName.contains(QLatin1Char(',')) || newName.contains(QLatin1Char('\n'))) {
        return;
    }
    if (global) {
        m_globalSubtitleStyles.erase(oldName);
        m_globalSubtitleStyles[newName] = style;
        return;
    }
    m_subtitleStyles.erase(oldName);
    m_subtitleStyles[newName] = style;
    if (oldName != newName) {
        for (auto &subtitle : m_subtitleList) {
            if (subtitle.second.styleName() == oldName) {
                subtitle.second.setStyleName(newName);
            }
        }
        for (QString &defaultStyle : m_defaultStyles) {
            if (defaultStyle == oldName) {
                defaultStyle = newName;
            }
        }
    }
    Q_EMIT modelChanged();
}

void SubtitleModel::deleteSubtitleStyle(const QString &name, bool global)
{
    if (global) {
        m_globalSubtitleStyles.erase(name);
    } else {
        if (name == QStringLiteral("Default")) {
            return;
        }
        // find all subtitles using this style and set them to default
        for (auto &subtitle : m_subtitleList) {
            if (subtitle.second.styleName() == name) {
                subtitle.second.setStyleName("Default");
            }
        }
        for (QString &defaultStyle : m_defaultStyles) {
            if (defaultStyle == name) {
                defaultStyle = QStringLiteral("Default");
            }
        }
        m_subtitleStyles.erase(name);
        Q_EMIT modelChanged();
    }
}

int SubtitleModel::createNewSubtitle(const QString subtitleName, int id)
{
    // Create new subtitle file
    QList<std::pair<int, QString>> keys = m_subtitlesList.keys();
    QStringList existingNames;
    int maxIx = 0;
    for (auto &l : keys) {
        existingNames << l.second;
        if (l.first > maxIx) {
            maxIx = l.first;
        }
    }
    maxIx++;
    int ix = m_subtitlesList.size() + 1;
    QString newName = subtitleName.trimmed();
    if (newName.isEmpty()) {
        newName = i18nc("@item:inlistbox subtitle track name", "Subtitle %1", ix);
    }
    if (existingNames.contains(newName)) {
        const QString baseName = newName;
        int suffix = 2;
        while (existingNames.contains(newName)) {
            newName = QStringLiteral("%1 %2").arg(baseName).arg(suffix++);
        }
    }
    const QString newPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), maxIx, true);
    m_subtitlesList.insert({maxIx, newName}, newPath);
    if (id >= 0) {
        // Duplicate existing subtitle. Flush first so a pending coalesced
        // write of the active track is included, and remove any stale
        // destination (a deleted track's id can be reused) or QFile::copy
        // fails silently and the new track shows the old file's cues.
        flushSubtitleFile();
        QString source = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), id, false);
        if (!QFile::exists(source)) {
            source = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), id, true);
        }
        QFile::remove(newPath);
        if (QFile::exists(source) && !QFile::copy(source, newPath)) {
            qWarning() << "Could not duplicate subtitle file" << source << "to" << newPath;
        }
    }
    if (m_timeline) {
        Q_EMIT m_timeline->subtitlesListChanged();
    }
    return m_subtitlesList.size();
}

bool SubtitleModel::deleteSubtitle(int ix)
{
    QMapIterator<std::pair<int, QString>, QString> i(m_subtitlesList);
    bool success = false;
    std::pair<int, QString> matchingItem = {-1, QString()};
    while (i.hasNext()) {
        i.next();
        if (i.key().first == ix) {
            // Found a match
            matchingItem = i.key();
            success = true;
            break;
        }
    }
    if (success && matchingItem.first > -1) {
        if (m_subtitlesList.size() <= 1) {
            return false;
        }
        const int activeIx =
            pCore->currentDoc()->getSequenceProperty(m_timeline->uuid(), QStringLiteral("kdenlive:activeSubtitleIndex"), QStringLiteral("0")).toInt();
        if (activeIx == matchingItem.first) {
            // Switch to a surviving track first; otherwise the model and a
            // pending flush keep writing to the deleted track's file.
            for (auto it = m_subtitlesList.cbegin(); it != m_subtitlesList.cend(); ++it) {
                if (it.key().first != matchingItem.first) {
                    activateSubtitle(it.key().first);
                    break;
                }
            }
        }
        // Delete subtitle files
        const QString workPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), matchingItem.first, false);
        const QString finalPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), matchingItem.first, true);
        QFile::remove(workPath);
        QFile::remove(finalPath);
        // Remove entry from our subtitles list
        m_subtitlesList.remove(matchingItem);
    }
    if (m_timeline) {
        Q_EMIT m_timeline->subtitlesListChanged();
    }
    return success;
}

const QString SubtitleModel::subtitlesFilesToJson()
{
    QJsonArray list;
    QMapIterator<std::pair<int, QString>, QString> i(m_subtitlesList);
    std::pair<int, QString> oldSub = {-1, QString()};
    while (i.hasNext()) {
        i.next();
        QJsonObject currentSubtitle;
        currentSubtitle.insert(QLatin1String("name"), QJsonValue(i.key().second));
        currentSubtitle.insert(QLatin1String("id"), QJsonValue(i.key().first));
        currentSubtitle.insert(QLatin1String("file"), QJsonValue(i.value()));
        list.push_back(currentSubtitle);
    }
    QJsonDocument json(list);
    return QString::fromUtf8(json.toJson());
}

const QString SubtitleModel::globalStylesToJson()
{
    QJsonArray list;
    for (const auto &style : m_globalSubtitleStyles) {
        QJsonObject currentStyle;
        currentStyle.insert(QLatin1String("style"), QJsonValue(style.second.toString(style.first)));
        list.push_back(currentStyle);
    }
    QJsonDocument json(list);
    return QString::fromUtf8(json.toJson());
}

void SubtitleModel::activateSubtitle(int ix)
{
    if (!m_timeline || ix < 0) {
        return;
    }
    if (!m_subtitlesList.isEmpty()) {
        bool known = false;
        for (auto it = m_subtitlesList.cbegin(); it != m_subtitlesList.cend(); ++it) {
            known = known || it.key().first == ix;
        }
        if (!known) {
            qWarning() << "Refusing to activate unknown subtitle track" << ix;
            return;
        }
    }
    flushSubtitleFile();
    // int currentIx = pCore->currentDoc()->getSequenceProperty(m_timeline->uuid(), QStringLiteral("kdenlive:activeSubtitleIndex"),
    // QStringLiteral("0")).toInt(); if (currentIx == ix) {
    //     return;
    // }
    const QString workPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), ix, false);
    const QString finalPath = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), ix, true);
    if (!QFile::exists(workPath) && QFile::exists(finalPath)) {
        QFile::copy(finalPath, workPath);
    }
    QFile file(workPath);
    if (!file.exists()) {
        // Create work file
        if (!file.open(QIODevice::WriteOnly)) {
            qWarning() << "Failed to create subtitle work file:" << workPath << file.errorString();
            return;
        }
        file.close();
    }

    const int oldCount = int(m_allSubtitles.size());
    if (oldCount > 0) {
        beginRemoveRows(QModelIndex(), 0, oldCount - 1);
    }
    m_subtitleList.clear();
    m_subtitleStyles.clear();
    m_scriptInfo.clear();
    m_maxLayer = 0;
    m_defaultStyles.clear();
    m_selected.clear();
    m_grabbedIds.clear();
    m_subtitlesFakePos.clear();
    m_activeSubLayer = 0;
    while (!m_allSubtitles.empty()) {
        deregisterSubtitle(m_allSubtitles.begin()->first);
    }
    if (oldCount > 0) {
        endRemoveRows();
    }
    pCore->currentDoc()->setSequenceProperty(m_timeline->uuid(), QStringLiteral("kdenlive:activeSubtitleIndex"), ix);
    parseSubtitle(workPath);
}

void SubtitleModel::setMaxLayer(int layer)
{
    layer = qMax(0, layer);
    if (layer > 50) {
        pCore->displayMessage(i18n("Cannot create more than %1 layers in subtitles.", layer), ErrorMessage);
        layer = 50;
    }
    m_maxLayer = layer;
    for (int i = m_defaultStyles.size(); i < m_maxLayer + 1; i++) {
        m_defaultStyles << "Default";
    }
    if (m_timeline) {
        Q_EMIT m_timeline->maxSubLayerChanged();
    }
}

void SubtitleModel::registerSubtitle(int id, std::pair<int, GenTime> startpos, bool temporary)
{
    Q_ASSERT(m_allSubtitles.count(id) == 0);
    m_allSubtitles.emplace(id, startpos);
    m_sortedIds.insert(std::lower_bound(m_sortedIds.begin(), m_sortedIds.end(), id), id);
    m_idByStart[startpos] = id;
    if (!temporary) {
        m_timeline->m_groups->createGroupItem(id);
    }
}

void SubtitleModel::deregisterSubtitle(int id, bool temporary)
{
    Q_ASSERT(m_allSubtitles.count(id) > 0);
    if (!temporary && isSelected(id)) {
        m_timeline->requestClearSelection(true);
    }
    m_idByStart.erase(m_allSubtitles.at(id));
    m_allSubtitles.erase(id);
    const auto sortedIt = std::lower_bound(m_sortedIds.begin(), m_sortedIds.end(), id);
    if (sortedIt != m_sortedIds.end() && *sortedIt == id) {
        m_sortedIds.erase(sortedIt);
    }
    if (!temporary) {
        m_timeline->m_groups->destructGroupItem(id);
    }
}

int SubtitleModel::positionForIndex(int id) const
{
    const auto it = std::lower_bound(m_sortedIds.cbegin(), m_sortedIds.cend(), id);
    return (it != m_sortedIds.cend() && *it == id) ? int(std::distance(m_sortedIds.cbegin(), it)) : -1;
}

bool SubtitleModel::hasSubtitle(int id) const
{
    return m_allSubtitles.find(id) != m_allSubtitles.end();
}

int SubtitleModel::count() const
{
    return m_allSubtitles.size();
}

GenTime SubtitleModel::getPosition(int id) const
{
    const auto it = m_allSubtitles.find(id);
    return it == m_allSubtitles.cend() ? GenTime() : it->second.second;
}

int SubtitleModel::getSubtitleIndex(int subId) const
{
    return positionForIndex(subId);
}

std::pair<int, std::pair<int, GenTime>> SubtitleModel::getSubtitleIdFromIndex(int index) const
{
    if (index < 0 || index >= static_cast<int>(m_sortedIds.size())) {
        return {-1, {-1, GenTime()}};
    }
    const int id = m_sortedIds.at(index);
    return {id, m_allSubtitles.at(id)};
}

int SubtitleModel::getSubtitleIdByPosition(int layer, int pos)
{
    return getIdForStartPos(layer, GenTime(pos, pCore->getCurrentFps()));
}

int SubtitleModel::getSubtitleIdAtPosition(int layer, int pos)
{
    std::unordered_set<int> sids = getItemsInRange(layer, pos, pos);
    if (!sids.empty()) {
        return *sids.begin();
    }
    return -1;
}

void SubtitleModel::cleanupSubtitleFakePos()
{
    std::vector<int> itemKeys;
    for (const auto &sub : m_subtitlesFakePos) {
        itemKeys.push_back(sub.first);
    }
    m_subtitlesFakePos.clear();
    for (auto &i : itemKeys) {
        Q_EMIT dataChanged(index(i), index(i), {SubtitleModel::FakeStartFrameRole});
    }
}

int SubtitleModel::getSubtitleFakePosFromIndex(int index) const
{
    auto search = m_subtitlesFakePos.find(index);
    if (search != m_subtitlesFakePos.end()) {
        return search->second;
    }
    return -1;
}

void SubtitleModel::setSubtitleFakePosFromIndex(int index, int pos)
{
    m_subtitlesFakePos[index] = pos;
}

std::unordered_set<int> SubtitleModel::getAllSubIds() const
{
    std::unordered_set<int> ids;
    for (std::map<int, std::pair<int, GenTime>>::const_iterator it = m_allSubtitles.cbegin(); it != m_allSubtitles.cend(); ++it) {
        ids.emplace(it->first);
    }
    return ids;
}

bool SubtitleModel::getIsDialogue(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return false;
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it != m_subtitleList.cend() && it->second.isDialogue();
}

void SubtitleModel::setIsDialogue(int id, bool isDialogue, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    bool oldIsDialogue = getIsDialogue(id);
    if (oldIsDialogue == isDialogue) {
        return;
    }
    Fun local_redo = [this, id, isDialogue, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setIsDialogue(isDialogue);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {IsDialogueRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun local_undo = [this, id, oldIsDialogue, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setIsDialogue(oldIsDialogue);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {IsDialogueRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

QString SubtitleModel::getStyleName(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return QString();
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? QString() : it->second.styleName();
}

void SubtitleModel::setStyleName(const int id, const QString &style, bool refreshModel)
{
    if (m_allSubtitles.count(id) == 0) {
        return;
    }
    const auto sub = m_subtitleList.find(m_allSubtitles.at(id));
    if (sub == m_subtitleList.end() || style == sub->second.styleName()) {
        return;
    }
    const QString oldStyle = sub->second.styleName();
    // Look the cue up by id on every (un)redo: capturing the map iterator
    // dangles as soon as the cue is moved (erase + reinsert) or deleted.
    auto apply = [this, id, refreshModel](const QString &styleName) {
        if (m_allSubtitles.count(id) == 0) {
            return false;
        }
        const auto it = m_subtitleList.find(m_allSubtitles.at(id));
        if (it == m_subtitleList.end()) {
            return false;
        }
        it->second.setStyleName(styleName);
        int row = getSubtitleIndex(id);
        if (row >= 0) {
            Q_EMIT dataChanged(index(row), index(row), {StyleNameRole});
        }
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun redo = [apply, style]() { return apply(style); };
    Fun undo = [apply, oldStyle]() { return apply(oldStyle); };
    if (redo()) {
        pCore->pushUndo(undo, redo, i18n("Assign a new style to a subtitle."));
    }
}

QString SubtitleModel::getName(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return QString();
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? QString() : it->second.name();
}

void SubtitleModel::setName(int id, const QString &name, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    QString oldName = getName(id);
    if (oldName == name) {
        return;
    }
    Fun local_redo = [this, id, name, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setName(name);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {NameRole});
        if (refreshModel) Q_EMIT modelChanged();
        return true;
    };
    Fun local_undo = [this, id, oldName, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setName(oldName);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {NameRole});
        if (refreshModel) Q_EMIT modelChanged();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

int SubtitleModel::getMarginL(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return 0;
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? 0 : it->second.marginL();
}

void SubtitleModel::setMarginL(int id, int marginL, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    int oldMarginL = getMarginL(id);
    if (oldMarginL == marginL) {
        return;
    }
    Fun local_redo = [this, id, marginL, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginL(marginL);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginLRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun local_undo = [this, id, oldMarginL, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginL(oldMarginL);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginLRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

int SubtitleModel::getMarginR(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return 0;
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? 0 : it->second.marginR();
}

void SubtitleModel::setMarginR(int id, int marginR, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    int oldMarginR = getMarginR(id);
    if (oldMarginR == marginR) {
        return;
    }
    Fun local_redo = [this, id, marginR, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginR(marginR);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginRRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun local_undo = [this, id, oldMarginR, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginR(oldMarginR);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginRRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

int SubtitleModel::getMarginV(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return 0;
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? 0 : it->second.marginV();
}

void SubtitleModel::setMarginV(int id, int marginV, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    int oldMarginV = getMarginV(id);
    if (oldMarginV == marginV) {
        return;
    }
    Fun local_redo = [this, id, marginV, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginV(marginV);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginVRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun local_undo = [this, id, oldMarginV, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setMarginV(oldMarginV);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {MarginVRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

QString SubtitleModel::getEffects(int id) const
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return QString();
    const auto it = m_subtitleList.find(m_allSubtitles.at(id));
    return it == m_subtitleList.cend() ? QString() : it->second.effect();
}

void SubtitleModel::setEffects(int id, const QString &effects, bool refreshModel)
{
    if (m_allSubtitles.find(id) == m_allSubtitles.end()) return;
    QString oldEffects = getEffects(id);
    if (oldEffects == effects) {
        return;
    }
    Fun local_redo = [this, id, effects, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setEffect(effects);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {EffectRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    Fun local_undo = [this, id, oldEffects, refreshModel]() {
        m_subtitleList.at(m_allSubtitles.at(id)).setEffect(oldEffects);
        int row = getSubtitleIndex(id);
        Q_EMIT dataChanged(index(row), index(row), {EffectRole});
        if (refreshModel) Q_EMIT modelChanged();
        pCore->refreshProjectMonitorOnce();
        return true;
    };
    local_redo();
    pCore->pushUndo(local_undo, local_redo, i18n("Edit subtitle"));
}

int SubtitleModel::activeSubLayer() const
{
    return m_activeSubLayer;
}

void SubtitleModel::setActiveSubLayer(int layer)
{
    const int clamped = qBound(0, layer, qMax(0, m_maxLayer));
    if (clamped == m_activeSubLayer) {
        return;
    }
    m_activeSubLayer = clamped;
    Q_EMIT activeSubLayerChanged();
}

QString SubtitleModel::previewSubtitlePath() const
{
    QString path = pCore->currentDoc()->subTitlePath(m_timeline->uuid(), 0, false);
    path = path.left(path.lastIndexOf(QStringLiteral(".ass")));
    path += "-preview.ass";
    return path;
}

const std::map<QString, QString> &SubtitleModel::scriptInfo() const
{
    return m_scriptInfo;
}

void SubtitleModel::setLayerDefaultStyle(int layer, const QString styleName)
{
    if (layer >= 0 && m_defaultStyles.size() > layer) {
        m_defaultStyles[layer] = styleName;
    }
}

const QString SubtitleModel::getLayerDefaultStyle(int layer) const
{
    if (layer >= 0 && m_defaultStyles.size() > layer) {
        return m_defaultStyles.at(layer);
    } else {
        return QStringLiteral("Default");
    }
}
