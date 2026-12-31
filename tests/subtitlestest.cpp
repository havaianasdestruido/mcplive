/*
    SPDX-FileCopyrightText: 2022 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-FileCopyrightText: 2022 Eric Jiang
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "catch.hpp"
#include "test_utils.hpp"
// test specific headers
#include "core.h"
#include "definitions.h"
#include "doc/docundostack.hpp"
#include "doc/kdenlivedoc.h"
#include <QDir>
#include <QTemporaryFile>
#include <qjsonarray.h>

using namespace fakeit;

TEST_CASE("Read subtitle file", "[Subtitles]")
{
    // Create timeline
    auto binModel = pCore->projectItemModel();
    binModel->clean();
    std::shared_ptr<DocUndoStack> undoStack = std::make_shared<DocUndoStack>(nullptr);

    // Here we do some trickery to enable testing.
    // We mock the project class so that the undoStack function returns our undoStack
    pCore->setCurrentProfile(QStringLiteral("dv_pal"));
    KdenliveDoc document(undoStack);
    pCore->projectManager()->testSetDocument(&document);
    QDateTime documentDate = QDateTime::currentDateTime();
    KdenliveTests::updateTimeline(false, QString(), QString(), documentDate, 0);
    auto timeline = document.getTimeline(document.uuid());
    pCore->projectManager()->testSetActiveTimeline(timeline);
    KdenliveTests::resetNextId();
    QDir dir = QDir::temp();

    QString documentId = QString::number(QDateTime::currentMSecsSinceEpoch());
    document.setDocumentProperty(QStringLiteral("documentid"), documentId);

    // Initialize subtitle model
    std::shared_ptr<SubtitleModel> subtitleModel = timeline->createSubtitleModel();

    SECTION("Load a subtitle file")
    {
        QString subtitleFile = sourcesPath + "/dataset/01.srt";
        bool ok;
        QByteArray guessedEncoding = SubtitleModel::guessFileEncoding(subtitleFile, &ok);
        CHECK(guessedEncoding == "UTF-8");
        subtitleModel->importSubtitle(subtitleFile, 0, false, 30.00, 30.00, guessedEncoding);
        // Ensure the 3 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 3);
        QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        QList<GenTime> sTime;
        QList<GenTime> controleTime;
        controleTime << GenTime(140, 25) << GenTime(265, 25) << GenTime(503, 25) << GenTime(628, 25) << GenTime(628, 25) << GenTime(875, 25);
        QStringList subtitlesText;
        QStringList control = {QStringLiteral("J'hésite à vérifier"), QStringLiteral("Ce test de sous-titres"), QStringLiteral("!! Quand même !!")};
        for (const auto &s : std::as_const(allSubs)) {
            subtitlesText << s.second.text();
            sTime << s.first.second;
            sTime << s.second.endTime();
        }
        // Ensure the texts are read correctly
        REQUIRE(subtitlesText == control);
        // Ensure timing is correct
        REQUIRE(sTime == controleTime);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    // TODO: qt6 fix
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    SECTION("Load a non-UTF-8 subtitle")
    {
        QString subtitleFile = sourcesPath + "/dataset/01-iso-8859-1.srt";
        bool ok;
        QByteArray guessedEncoding = SubtitleModel::guessFileEncoding(subtitleFile, &ok);
        qDebug() << "Guessed encoding: " << guessedEncoding;
        subtitleModel->importSubtitle(subtitleFile, 0, false, 30.00, 30.00, guessedEncoding);
        // Ensure the 3 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 3);
        QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        QStringList subtitlesText;
        QStringList control = {QStringLiteral("J'hésite à vérifier"), QStringLiteral("Ce test de sous-titres"), QStringLiteral("!! Quand même !!")};
        for (const auto &s : std::as_const(allSubs)) {
            subtitlesText << s.second.text();
        }
        // Ensure that non-ASCII characters are read correctly
        CHECK(subtitlesText == control);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }
#endif

    SECTION("Load ASS file with commas")
    {
        QString subtitleFile = sourcesPath + "/dataset/subs-with-commas.ass";
        bool ok;
        QByteArray guessedEncoding = SubtitleModel::guessFileEncoding(subtitleFile, &ok);
        qDebug() << "Guessed encoding: " << guessedEncoding;
        subtitleModel->importSubtitle(subtitleFile, 0, false, 30.00, 30.00, guessedEncoding);
        // Ensure all 2 lines are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        QStringList subtitlesText;
        QStringList control = {QStringLiteral("Line with one comma, second part."), QStringLiteral("Line with two commas, second part, third part.")};
        for (const auto &s : std::as_const(allSubs)) {
            subtitlesText << s.second.text();
        }
        // Ensure that non-ASCII characters are read correctly
        CHECK(subtitlesText == control);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Load ASS file with broken KdenliveExtradata")
    {
        // Regression: extradata lines without ':' split to one element and
        // the parser indexed extraData[1] out of bounds.
        QString subtitleFile = sourcesPath + "/dataset/subs-broken-extradata.ass";
        subtitleModel->importSubtitle(subtitleFile, 0, false, 30.00, 30.00, QByteArrayLiteral("UTF-8"));
        REQUIRE(subtitleModel->rowCount() == 1);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Load a broken subtitle file")
    {
        QString subtitleFile = sourcesPath + "/dataset/02.srt";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 2 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        QList<GenTime> sTime;
        QList<GenTime> controleTime;
        controleTime << GenTime(140, 25) << GenTime(265, 25) << GenTime(628, 25) << GenTime(875, 25);
        QStringList subtitlesText;
        QStringList control = {QStringLiteral("J'hésite à vérifier"), QStringLiteral("!! Quand même !!")};
        for (const auto &s : allSubs) {
            subtitlesText << s.second.text();
            sTime << s.first.second;
            sTime << s.second.endTime();
        }
        // Ensure the texts are read correctly
        REQUIRE(subtitlesText == control);
        // Ensure timing is correct
        REQUIRE(sTime == controleTime);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Preserve multiple spaces in subtitles")
    {
        QString subtitleFile = sourcesPath + "/dataset/multiple-spaces.srt";
        subtitleModel->importSubtitle(subtitleFile);
        const QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        CHECK(allSubs.at(0).second.text().toStdString() == "three   spaces");
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Load SBV subtitle file")
    {
        QString subtitleFile = sourcesPath + "/dataset/01.sbv";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 3 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 3);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Load VTT subtitle file")
    {
        QString subtitleFile = sourcesPath + "/dataset/01.vtt";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 2 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Load SRT subtitle file with two dots")
    {
        QString subtitleFile = sourcesPath + "/dataset/subs-with-two-dots.srt";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 2 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Subtitles get whitespace removed at start and end of comment")
    {
        const QString subtitleFile = sourcesPath + "/dataset/extra-whitespace.srt";
        subtitleModel->importSubtitle(subtitleFile);

        // Add another subtitle starting with a newline, which would be invalid in an SRT
        const int subId = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(60)},
                                           SubtitleEvent(true, GenTime(80), "Default", "", 0, 0, 0, "", QStringLiteral("\n   some more whitespaces  \n")),
                                           false, false));
        REQUIRE(subtitleModel->rowCount() == 2);

        const auto allSubs = subtitleModel->getAllSubtitles();
        CHECK(allSubs.at(0).second.text() == "surrounded by whitespace");
        CHECK(allSubs.at(1).second.text() == "some more whitespaces");

        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Comments in SRT export have no leading or trailing whitespace")
    {
        const int subId = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(60)},
                                           SubtitleEvent(true, GenTime(80), "Default", "", 0, 0, 0, "", QStringLiteral("\n   surrounded by whitespace  \n")),
                                           false, false));
        REQUIRE(subtitleModel->rowCount() == 1);

        QTemporaryFile tmp;
        REQUIRE(tmp.open());
        tmp.close();

        subtitleModel->saveSubtitleData(subtitleModel->toJson(), tmp.fileName());

        REQUIRE(tmp.open());
        CHECK(tmp.readAll().toStdString() == R"(1
00:01:00,000 --> 00:01:20,000
surrounded by whitespace

)");

        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Subtitle snap points are registered once")
    {
        int subId = KdenliveTests::getNextId();
        double fps = pCore->getCurrentFps();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(70, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello")), false, false));
        // The timeline snaps hold the subtitle start and end exactly once
        REQUIRE(timeline->checkConsistency({50, 70}));
        subtitleModel->removeAllSubtitles();
        REQUIRE(timeline->checkConsistency());
    }

    SECTION("Ensure 2 subtitles cannot be place at same frame position")
    {
        // In our current implementation, having 2 subtitles at same start time is not allowed
        int subId = KdenliveTests::getNextId();
        int subId2 = KdenliveTests::getNextId();
        int subId3 = KdenliveTests::getNextId();
        double fps = pCore->getCurrentFps();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(70, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello")), false, false));
        REQUIRE(subtitleModel->addSubtitle(subId2, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(90, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello2")), false, false) == false);
        REQUIRE(subtitleModel->addSubtitle(subId3, {0, GenTime(100, fps)},
                                           SubtitleEvent(true, GenTime(140, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Second")), false, false));
        REQUIRE(subtitleModel->rowCount() == 2);
        REQUIRE(subtitleModel->moveSubtitle(subId, 0, GenTime(100, fps), false, false) == false);
        REQUIRE(subtitleModel->moveSubtitle(subId, 0, GenTime(300, fps), false, false));
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Ensure we cannot cut overlapping subtitles (it would create 2 subtitles at same frame position")
    {
        // In our current implementation, having 2 subtitles at same start time is not allowed
        int subId = KdenliveTests::getNextId();
        int subId2 = KdenliveTests::getNextId();
        double fps = pCore->getCurrentFps();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(70, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello")), false, false));
        REQUIRE(subtitleModel->addSubtitle(subId2, {0, GenTime(60, fps)},
                                           SubtitleEvent(true, GenTime(90, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello2")), false, false));
        REQUIRE(subtitleModel->rowCount() == 2);
        REQUIRE(timeline->requestClipsGroup({subId, subId2}));
        REQUIRE_FALSE(TimelineFunctions::requestClipCut(timeline, subId, 65));
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Cut all clips also cuts subtitles on every layer")
    {
        int subId = KdenliveTests::getNextId();
        double fps = pCore->getCurrentFps();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(70, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello")), false, false));
        REQUIRE(subtitleModel->getMaxLayer() == 0);
        REQUIRE(TimelineFunctions::requestClipCutAll(timeline, 60));
        REQUIRE(subtitleModel->rowCount() == 2);
        undoStack->undo();
        REQUIRE(subtitleModel->rowCount() == 1);

        // Add a subtitle on a second layer
        subtitleModel->requestCreateLayer();
        int subId2 = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId2, {1, GenTime(55, fps)},
                                           SubtitleEvent(true, GenTime(80, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello2")), false, false));
        REQUIRE(subtitleModel->getMaxLayer() == 1);
        REQUIRE(TimelineFunctions::requestClipCutAll(timeline, 60));
        REQUIRE(subtitleModel->rowCount() == 4);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Delete a subtitle layer with overlapping starts in ID order")
    {
        const double fps = pCore->getCurrentFps();
        subtitleModel->setMaxLayer(3);
        std::vector<int> ids(4);
        // Higher layers have lower IDs, so an ID-ordered move would encounter occupied destinations.
        for (int layer = 3; layer >= 0; --layer) {
            ids[layer] = KdenliveTests::getNextId();
            REQUIRE(subtitleModel->addSubtitle(ids[layer], {layer, GenTime(10, fps)},
                                               SubtitleEvent(true, GenTime(30, fps), "Default", "", 0, 0, 0, "", QString::number(layer)), false, false));
        }
        subtitleModel->requestDeleteLayer(1);
        REQUIRE(subtitleModel->getMaxLayer() == 2);
        REQUIRE(subtitleModel->rowCount() == 3);
        CHECK_FALSE(subtitleModel->hasSubtitle(ids[1]));
        CHECK(subtitleModel->getLayerForId(ids[0]) == 0);
        CHECK(subtitleModel->getLayerForId(ids[2]) == 1);
        CHECK(subtitleModel->getLayerForId(ids[3]) == 2);
        for (int layer : {0, 2, 3}) {
            CHECK(subtitleModel->getStartPosForId(ids[layer]) == GenTime(10, fps));
            CHECK(subtitleModel->getText(ids[layer]) == QString::number(layer));
        }
        undoStack->undo();
        REQUIRE(subtitleModel->rowCount() == 4);
        CHECK(subtitleModel->getMaxLayer() == 3);
        for (int layer = 0; layer < 4; ++layer) {
            CHECK(subtitleModel->getLayerForId(ids[layer]) == layer);
            CHECK(subtitleModel->getText(ids[layer]) == QString::number(layer));
        }
        undoStack->redo();
        REQUIRE(subtitleModel->rowCount() == 3);
        CHECK(subtitleModel->getMaxLayer() == 2);
        CHECK_FALSE(subtitleModel->hasSubtitle(ids[1]));
        CHECK(subtitleModel->getLayerForId(ids[2]) == 1);
        CHECK(subtitleModel->getLayerForId(ids[3]) == 2);
        undoStack->clear();
        subtitleModel->removeAllSubtitles();
    }

    SECTION("Query subtitle ranges across layers")
    {
        const double fps = pCore->getCurrentFps();
        subtitleModel->setMaxLayer(1);
        auto add = [&](int layer, int start, int end) {
            int id = KdenliveTests::getNextId();
            REQUIRE(subtitleModel->addSubtitle(id, {layer, GenTime(start, fps)},
                                               SubtitleEvent(true, GenTime(end, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Subtitle")), false, false));
            return id;
        };
        // Insert out of time order, including equal starts and overlapping events on different layers.
        const int later = add(0, 100, 150);
        const int first = add(0, 10, 20);
        const int overlapping = add(1, 10, 40);
        const int boundary = add(0, 30, 50);

        CHECK(subtitleModel->getItemsInRange(-1, 0, -1) == std::unordered_set<int>{later, first, overlapping, boundary});
        CHECK(subtitleModel->getItemsInRange(0, 0, -1) == std::unordered_set<int>{later, first, boundary});
        CHECK(subtitleModel->getItemsInRange(1, 0, -1) == std::unordered_set<int>{overlapping});
        CHECK(subtitleModel->getItemsInRange(-1, 20, 30) == std::unordered_set<int>{overlapping, boundary});
        CHECK(subtitleModel->getItemsInRange(-1, 20, 20) == std::unordered_set<int>{overlapping});
        CHECK(subtitleModel->getItemsInRange(-1, 10, 10) == std::unordered_set<int>{first, overlapping});
        CHECK(subtitleModel->getItemsInRange(-1, 40, 40) == std::unordered_set<int>{boundary});
        CHECK(subtitleModel->getItemsInRange(-1, 50, 99).empty());
        CHECK(subtitleModel->getItemsInRange(2, 0, -1).empty());

        REQUIRE(subtitleModel->moveSubtitle(overlapping, 1, GenTime(200, fps), false, false));
        CHECK(subtitleModel->getItemsInRange(-1, 20, 30) == std::unordered_set<int>{boundary});
        CHECK(subtitleModel->getItemsInRange(1, 200, -1) == std::unordered_set<int>{overlapping});
        subtitleModel->switchLocked();
        CHECK(subtitleModel->getItemsInRange(-1, 0, -1).empty());
        subtitleModel->switchLocked();
        subtitleModel->removeAllSubtitles();
        CHECK(subtitleModel->getItemsInRange(-1, 0, -1).empty());
    }

    SECTION("Read start/end time of the subtitles")
    {
        // srt
        QString subtitleFile = sourcesPath + "/dataset/01.srt";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 3 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 3);
        QList<std::pair<std::pair<int, GenTime>, SubtitleEvent>> allSubs = subtitleModel->getAllSubtitles();
        REQUIRE(allSubs.at(0).first.second.ms() - 5600 < 40);
        REQUIRE(allSubs.at(0).second.endTime().ms() - 10600 < 40);
        REQUIRE(allSubs.at(1).first.second.ms() - 20120 < 40);
        REQUIRE(allSubs.at(1).second.endTime().ms() - 25120 < 40);
        REQUIRE(allSubs.at(2).first.second.ms() - 25120 < 40);
        REQUIRE(allSubs.at(2).second.endTime().ms() - 35000 < 40);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);

        // sbv
        subtitleFile = sourcesPath + "/dataset/01.sbv";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 3 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 3);
        allSubs = subtitleModel->getAllSubtitles();
        REQUIRE(allSubs.at(0).first.second.ms() - 150000 < 40);
        REQUIRE(allSubs.at(0).second.endTime().ms() - 286000 < 40);
        REQUIRE(allSubs.at(1).first.second.ms() - 342000 < 40);
        REQUIRE(allSubs.at(1).second.endTime().ms() - 353000 < 40);
        REQUIRE(allSubs.at(2).first.second.ms() - 411000 < 40);
        REQUIRE(allSubs.at(2).first.second.ms() - 415000 < 40);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);

        // vtt
        subtitleFile = sourcesPath + "/dataset/01.vtt";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 2 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        allSubs = subtitleModel->getAllSubtitles();
        REQUIRE(allSubs.at(0).first.second.ms() - 600 < 40);
        REQUIRE(allSubs.at(0).second.endTime().ms() - 2000 < 40);
        REQUIRE(allSubs.at(1).first.second.ms() - 2400 < 40);
        REQUIRE(allSubs.at(1).second.endTime().ms() - 4400 < 40);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);

        // ASS
        subtitleFile = sourcesPath + "/dataset/subs-with-commas.ass";
        subtitleModel->importSubtitle(subtitleFile);
        // Ensure the 2 dialogues are loaded
        REQUIRE(subtitleModel->rowCount() == 2);
        allSubs = subtitleModel->getAllSubtitles();
        REQUIRE(allSubs.at(0).first.second.ms() - 580 < 40);
        REQUIRE(allSubs.at(0).second.endTime().ms() - 2980 < 40);
        REQUIRE(allSubs.at(1).first.second.ms() - 4330 < 40);
        REQUIRE(allSubs.at(1).second.endTime().ms() - 9100 < 40);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }


    SECTION("Malformed subtitle input does not crash or shift cues")
    {
        // Garbage/negative times are invalid, never an abort or a +1s shift.
        CHECK(SubtitleEvent::stringtoTime(QStringLiteral("-->"), 25).seconds() < 0);
        CHECK(SubtitleEvent::stringtoTime(QStringLiteral("-00:00:01,000"), 25).seconds() < 0);
        CHECK(SubtitleEvent::stringtoTime(QStringLiteral("00:00:01,5"), 25).ms() == 1520); // 1.5s at 25fps frame-aligns to 1.52s
        // ASS centisecond rounding carries instead of emitting ".100".
        CHECK(SubtitleEvent::timeToString(GenTime(1.999), 0) == QStringLiteral("00:00:02.00"));
        CHECK(SubtitleEvent::timeToString(GenTime(-5.0), 1) == QStringLiteral("00:00:00,000"));
        // Truncated Style lines keep defaults instead of aborting.
        const SubtitleStyle truncated(QStringLiteral("Style: Default,Arial"));
        CHECK(truncated.fontName() == QStringLiteral("Arial"));

        const QString base = QDir::temp().absoluteFilePath(QStringLiteral("mcplive-subtest-%1").arg(documentId));
        const auto writeFile = [](const QString &path, const QByteArray &content) {
            QFile file(path);
            REQUIRE(file.open(QIODevice::WriteOnly));
            file.write(content);
            file.close();
        };
        // SRT without index numbers, no-space arrow, uppercase extension.
        writeFile(base + QStringLiteral(".SRT"),
                  "00:00:01,000-->00:00:02,000\nsem indice\n\n2\n00:00:03,000  -->  00:00:04,000\nespacos\n");
        subtitleModel->importSubtitle(base + QStringLiteral(".SRT"));
        REQUIRE(subtitleModel->rowCount() == 2);
        subtitleModel->removeAllSubtitles();
        // VTT cue identifier must not leak into the text.
        writeFile(base + QStringLiteral(".vtt"), "WEBVTT\n\ncue-1\n00:00:01.000 --> 00:00:02.000 align:start\nola\n");
        subtitleModel->importSubtitle(base + QStringLiteral(".vtt"));
        REQUIRE(subtitleModel->rowCount() == 1);
        CHECK(subtitleModel->getAllSubtitles().at(0).second.text() == QStringLiteral("ola"));
        subtitleModel->removeAllSubtitles();
        // ASS without blank lines between sections, truncated style line.
        writeFile(base + QStringLiteral(".ass"),
                  "[Script Info]\nTitle: t\n[V4+ Styles]\nFormat: Name, Fontname, Fontsize\nStyle: Default,Arial,60\n[Events]\n"
                  "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                  "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,ola    mundo\n");
        subtitleModel->importSubtitle(base + QStringLiteral(".ass"));
        REQUIRE(subtitleModel->rowCount() == 1);
        CHECK(subtitleModel->getAllSubtitles().at(0).second.text() == QStringLiteral("ola    mundo"));
        subtitleModel->removeAllSubtitles();
        QFile::remove(base + QStringLiteral(".SRT"));
        QFile::remove(base + QStringLiteral(".vtt"));
        QFile::remove(base + QStringLiteral(".ass"));
    }

    SECTION("Load malformed ASS without blank lines or valid styles")
    {
        QTemporaryFile tmp(QDir::tempPath() + QStringLiteral("/kdenlive-fuzz-XXXXXX.ASS"));
        REQUIRE(tmp.open());
        tmp.write("[Script Info]\nTitle: fuzz\n"
                  "[Kdenlive Extradata]\nMaxLayer\nDefaultStyles\nGarbageLine\n"
                  "[V4+ Styles]\n; a comment\nStyle: Broken,Arial\n"
                  "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                  "Dialogue: 0,0:00:01.00,0:00:02.50,UndefinedStyle,,0,0,0,,ol\xc3\xa1 \xf0\x9f\x8e\xac, com v\xc3\xadrgula\n"
                  "Dialogue: 0,garbage,also-bad,Default,,0,0,0,,dropped\n"
                  "Random junk line\n");
        tmp.close();
        subtitleModel->importSubtitle(tmp.fileName());
        REQUIRE(subtitleModel->rowCount() == 1);
        const auto allSubs = subtitleModel->getAllSubtitles();
        CHECK(allSubs.at(0).second.text().contains(QStringLiteral("com v")));
        // Undefined style must not throw.
        CHECK(subtitleModel->getSubtitleStyle(QStringLiteral("UndefinedStyle")).fontSize() > 0);
        subtitleModel->removeAllSubtitles();
        REQUIRE(subtitleModel->rowCount() == 0);
    }

    SECTION("Stale subtitle ids do not crash and delete undo restores the full event")
    {
        const double fps = pCore->getCurrentFps();
        const int subId = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(false, GenTime(70, fps), "Fancy", "actor", 1, 2, 3, "Banner;1;0", QStringLiteral("Hello")), false,
                                           false));
        // Unknown / already-deleted ids are a no-op, not an exception.
        CHECK(subtitleModel->getSubtitlePlaytime(999999) == 0);
        CHECK(subtitleModel->getSubtitleEnd(999999) == 0);
        CHECK(subtitleModel->getInOut(999999) == QPair<int, int>(0, 0));
        subtitleModel->setStyleName(999999, QStringLiteral("Other"));
        subtitleModel->setMarginL(999999, 5);
        subtitleModel->deleteSubtitle(0, 12345, 12445, QStringLiteral("ghost"));
        REQUIRE(subtitleModel->rowCount() == 1);
        // Style change, then move (erase + reinsert), then undo both: the
        // style undo must find the cue by id, not via a dangling iterator.
        subtitleModel->setStyleName(subId, QStringLiteral("Other"));
        CHECK(subtitleModel->getStyleName(subId) == QStringLiteral("Other"));
        REQUIRE(subtitleModel->moveSubtitle(subId, 0, GenTime(100, fps), false, false));
        undoStack->undo();
        CHECK(subtitleModel->getStyleName(subId) == QStringLiteral("Fancy"));
        // QML delete + undo restores style/name/margins/effect/dialogue flag.
        subtitleModel->deleteSubtitle(0, 100, 120, QStringLiteral("Hello"));
        REQUIRE(subtitleModel->rowCount() == 0);
        undoStack->undo();
        REQUIRE(subtitleModel->rowCount() == 1);
        const auto restored = subtitleModel->getAllSubtitles().at(0).second;
        CHECK(restored.styleName() == QStringLiteral("Fancy"));
        CHECK(restored.name() == QStringLiteral("actor"));
        CHECK(restored.marginL() == 1);
        CHECK(restored.marginR() == 2);
        CHECK(restored.marginV() == 3);
        CHECK(restored.effect() == QStringLiteral("Banner;1;0"));
        CHECK_FALSE(restored.isDialogue());
        undoStack->clear();
        subtitleModel->removeAllSubtitles();
    }

    SECTION("Resize/cut/move reject degenerate geometry")
    {
        const double fps = pCore->getCurrentFps();
        const int subId = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(50, fps)},
                                           SubtitleEvent(true, GenTime(70, fps), "Default", "", 0, 0, 0, "", QStringLiteral("Hello")), false, false));
        Fun undo = []() { return true; };
        Fun redo = []() { return true; };
        CHECK_FALSE(subtitleModel->requestResize(999999, 10, true, undo, redo, false));
        CHECK_FALSE(subtitleModel->requestResize(subId, 0, true, undo, redo, false));
        CHECK_FALSE(subtitleModel->requestResize(subId, -5, true, undo, redo, false));
        // Left resize that would start before frame 0.
        CHECK_FALSE(subtitleModel->requestResize(subId, 100, false, undo, redo, false));
        CHECK(subtitleModel->getSubtitleEnd(subId) == 70);
        // Cutting exactly at the start frame must not create a zero cue.
        CHECK(subtitleModel->cutSubtitle(0, 50, undo, redo, true) == -1);
        REQUIRE(subtitleModel->rowCount() == 1);
        CHECK_FALSE(subtitleModel->moveSubtitle(subId, -1, GenTime(100, fps), false, false));
        CHECK_FALSE(subtitleModel->moveSubtitle(subId, 51, GenTime(100, fps), false, false));
        CHECK_FALSE(subtitleModel->moveSubtitle(subId, 0, GenTime(-10, fps), false, false));
        CHECK(subtitleModel->getLayerForId(subId) == 0);
        // Blank after the last cue is not negative.
        CHECK(subtitleModel->getBlankSizeAtPos(0, 100) == 31);
        CHECK(subtitleModel->getBlankSizeAtPos(0, 60) == 0);
        subtitleModel->removeAllSubtitles();
    }

    SECTION("Layer create/delete keep maxLayer and default styles in sync")
    {
        const double fps = pCore->getCurrentFps();
        subtitleModel->setMaxLayer(1);
        subtitleModel->setLayerDefaultStyle(0, QStringLiteral("StyleZero"));
        subtitleModel->setLayerDefaultStyle(1, QStringLiteral("StyleOne"));
        const int subId = KdenliveTests::getNextId();
        REQUIRE(subtitleModel->addSubtitle(subId, {1, GenTime(10, fps)},
                                           SubtitleEvent(true, GenTime(30, fps), "Default", "", 0, 0, 0, "", QStringLiteral("L1")), false, false));
        // Invalid layers are no-ops (deleteLayer(-1) used to delete the top layer).
        subtitleModel->requestDeleteLayer(-1);
        subtitleModel->requestDeleteLayer(7);
        CHECK(subtitleModel->getMaxLayer() == 1);
        REQUIRE(subtitleModel->rowCount() == 1);
        // Deleting layer 0 shifts cue and its default style down together.
        subtitleModel->requestDeleteLayer(0);
        CHECK(subtitleModel->getMaxLayer() == 0);
        CHECK(subtitleModel->getLayerForId(subId) == 0);
        CHECK(subtitleModel->getLayerDefaultStyle(0) == QStringLiteral("StyleOne"));
        undoStack->undo();
        CHECK(subtitleModel->getMaxLayer() == 1);
        CHECK(subtitleModel->getLayerForId(subId) == 1);
        CHECK(subtitleModel->getLayerDefaultStyle(0) == QStringLiteral("StyleZero"));
        CHECK(subtitleModel->getLayerDefaultStyle(1) == QStringLiteral("StyleOne"));
        undoStack->clear();
        // Deleting the only layer keeps one empty layer, never maxLayer -1.
        subtitleModel->requestDeleteLayer(1);
        subtitleModel->requestDeleteLayer(0);
        CHECK(subtitleModel->getMaxLayer() == 0);
        CHECK(subtitleModel->rowCount() == 0);
        // Locked model: layer ops must not shrink/grow maxLayer behind the lock.
        subtitleModel->switchLocked();
        subtitleModel->requestCreateLayer();
        subtitleModel->requestDeleteLayer(0);
        CHECK(subtitleModel->getMaxLayer() == 0);
        subtitleModel->switchLocked();
        undoStack->clear();
        subtitleModel->removeAllSubtitles();
    }

    SECTION("Import malformed-but-common SRT/VTT/ASS variants")
    {
        const auto writeTemp = [](const QString &suffix, const QString &content) {
            const QString path = QDir::temp().absoluteFilePath(QStringLiteral("mcplive-sub-test-") + QString::number(QDateTime::currentMSecsSinceEpoch()) + suffix);
            QFile file(path);
            REQUIRE(file.open(QIODevice::WriteOnly | QIODevice::Text));
            file.write(content.toUtf8());
            file.close();
            return path;
        };
        const auto texts = [&]() {
            QStringList out;
            for (const auto &sub : subtitleModel->getAllSubtitles()) {
                out << sub.second.text();
            }
            return out;
        };

        // Index-less SRT, no blank separator, uppercase extension, and a
        // dialogue line containing an arrow that is not a timing line.
        QString path = writeTemp(QStringLiteral(".SRT"),
                                 QString::fromUtf8("00:00:01,000 --> 00:00:02,000\nFirst --> still text\n"
                                                "2\n00:00:03,000 --> 00:00:04,500\nSecond \xF0\x9F\x8E\xAC\n"));
        subtitleModel->importSubtitle(path, 0, true);
        CHECK(texts() == QStringList({QStringLiteral("First --> still text"), QString::fromUtf8("Second \xF0\x9F\x8E\xAC")}));
        subtitleModel->removeAllSubtitles();
        QFile::remove(path);

        // WebVTT: header metadata, NOTE block, cue identifier, cue
        // settings and inline markup must not leak into cue text.
        path = writeTemp(QStringLiteral(".vtt"),
                         QStringLiteral("WEBVTT - title\nKind: captions\n\nNOTE\nignored --> note\n\n"
                                        "cue-1\n00:00:01.000 --> 00:00:02.000 position:50% align:center\n<v Alice>Hello &amp; welcome</v>\n\n"
                                        "00:00:03.000 --> 00:00:04.000\nSecond line\n"));
        subtitleModel->importSubtitle(path, 0, true);
        CHECK(texts() == QStringList({QStringLiteral("Hello & welcome"), QStringLiteral("Second line")}));
        subtitleModel->removeAllSubtitles();
        QFile::remove(path);

        // ASS: sections glued without blank lines, a comment event, a
        // short style line, a malformed extradata line and reordered
        // event Format fields.
        path = writeTemp(QStringLiteral(".ass"),
                         QStringLiteral("[Script Info]\nTitle: T\n[V4+ Styles]\n"
                                        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, "
                                        "StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
                                        "Style: Default,Arial,24,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,1,2,10,10,18,0\n"
                                        "Style: Broken,Arial\n; a comment\n[Kdenlive Extradata]\nMaxLayer\n[Events]\n"
                                        "Format: Start, End, Layer, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
                                        "Dialogue: 0:00:01.00,0:00:02.00,0,Default,,0,0,0,,Visible, with comma\n"
                                        "Comment: 0:00:03.00,0:00:04.00,0,Default,,0,0,0,,Hidden comment\n"));
        subtitleModel->importSubtitle(path, 0, true);
        CHECK(texts() == QStringList({QStringLiteral("Visible, with comma")}));
        subtitleModel->removeAllSubtitles();
        QFile::remove(path);
        REQUIRE(subtitleModel->rowCount() == 0);
    }


    binModel->clean();
    pCore->projectManager()->closeCurrentDocument(false, false);
}

TEST_CASE("Malformed ASS style lines keep defaults", "[Subtitles]")
{
    // Truncated/garbage Style lines used to abort via QList::at().
    for (const QString &line : {QString(), QStringLiteral("garbage"), QStringLiteral("Style: Default,Arial"),
                                QStringLiteral("Style: Default,Arial,notanumber,&HZZ")}) {
        SubtitleStyle style(line);
        CHECK(style.fontSize() > 0);
        CHECK(style.primaryColour().isValid());
        CHECK(!style.toString(QStringLiteral("Default")).isEmpty());
    }
    SubtitleStyle full(QStringLiteral("Style: Default,Arial,20,&H000000FF,&H000000FF,&H00000000,&H00000000,0,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1"));
    CHECK(full.fontName() == QStringLiteral("Arial"));
    CHECK(full.fontSize() == 20);
    CHECK(full.primaryColour().red() == 255);
}

TEST_CASE("Subtitle timestamps reject malformed input", "[Subtitles]")
{
    for (const QString &bad : {QString(), QStringLiteral("garbage"), QStringLiteral("12"), QStringLiteral("1:2:3:4"),
                               QStringLiteral("-1:00:00,000"), QStringLiteral("999999999:59:59,999"), QStringLiteral("0:00:01."),
                               QStringLiteral("0:00:01,00x")}) {
        CHECK(SubtitleEvent::stringtoTime(bad, 25).ms() == 0);
    }
    CHECK(SubtitleEvent::stringtoTime(QStringLiteral("0:00:01,000"), 25, 0).ms() == 0);
    CHECK(SubtitleEvent::stringtoTime(QStringLiteral("0:00:01,000"), 0).ms() == 0);
    // .5 / .50 / .500 are the same instant in VTT, ASS and SRT spelling.
    CHECK(SubtitleEvent::stringtoTime(QStringLiteral("0:00:01.5"), 1000).ms() == 1500);
    CHECK(SubtitleEvent::stringtoTime(QStringLiteral("0:00:01.50"), 1000).ms() == 1500);
    CHECK(SubtitleEvent::stringtoTime(QStringLiteral("0:00:01,500"), 1000).ms() == 1500);
    CHECK(SubtitleEvent::timeToString(GenTime(1.999), 0) == QStringLiteral("00:00:02.00"));
    CHECK(SubtitleEvent::timeToString(GenTime(-3661.5), 0) == QStringLiteral("00:00:00.00"));
    CHECK(SubtitleEvent::timeToString(GenTime(-3661.5), 1) == QStringLiteral("00:00:00,000"));
}

TEST_CASE("Embedded subtitle zone uses zone-relative clamped end times", "[Subtitles][Render]")
{
    auto binModel = pCore->projectItemModel();
    binModel->clean();
    std::shared_ptr<DocUndoStack> undoStack = std::make_shared<DocUndoStack>(nullptr);
    pCore->setCurrentProfile(QStringLiteral("dv_pal")); // 25 fps
    KdenliveDoc document(undoStack);
    pCore->projectManager()->testSetDocument(&document);
    KdenliveTests::updateTimeline(false, QString(), QString(), QDateTime::currentDateTime(), 0);
    auto timeline = document.getTimeline(document.uuid());
    pCore->projectManager()->testSetActiveTimeline(timeline);
    KdenliveTests::resetNextId();
    document.setDocumentProperty(QStringLiteral("documentid"), QString::number(QDateTime::currentMSecsSinceEpoch()));
    std::shared_ptr<SubtitleModel> subtitleModel = timeline->createSubtitleModel();

    // Cue at 10-12s (frames 250-300 at 25fps).
    const int subId = KdenliveTests::getNextId();
    REQUIRE(subtitleModel->addSubtitle(subId, {0, GenTime(250, 25)},
                                       SubtitleEvent(true, GenTime(300, 25), "Default", "", 0, 0, 0, "", QStringLiteral("zone cue")), false, false));

    QTemporaryFile tmp(QDir::temp().absoluteFilePath(QStringLiteral("kdenlive-zone-XXXXXX.srt")));
    REQUIRE(tmp.open());
    tmp.close();
    // Zone 8-11s: cue must embed as 2-3s, not 2-12s.
    subtitleModel->subtitleFileFromZone(200, 275, tmp.fileName());
    REQUIRE(tmp.open());
    const QString embedded = QString::fromUtf8(tmp.readAll());
    tmp.close();
    REQUIRE(embedded.contains(QStringLiteral("00:00:02,000 --> 00:00:03,000")));
    REQUIRE(embedded.contains(QStringLiteral("zone cue")));

    binModel->clean();
    pCore->projectManager()->closeCurrentDocument(false, false);
}
