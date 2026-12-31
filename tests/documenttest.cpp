/*
    SPDX-FileCopyrightText: 2017-2019 Nicolas Carion <french.ebook.lover@gmail.com>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "test_utils.hpp"
// test specific headers
#include "doc/documentchecker.h"
#include "xml/xml.hpp"

TEST_CASE("Basic tests of the document checker parts", "[DocumentChecker]")
{
    QString path = sourcesPath + "/dataset/test-mix.kdenlive";

    SECTION("Asset functions")
    {
        QDomDocument doc;
        Xml::docContentFromFile(doc, path, false);

        QStringList filters = KdenliveTests::getAssetsServiceIds(doc, QStringLiteral("filter"));
        CHECK(filters == QStringList({"audiolevel", "avfilter.fieldorder", "panner", "volume"}));
        qDebug() << filters;

        KdenliveTests::removeAssetsById(doc, QStringLiteral("filter"), QStringList({"volume"}));
        filters = KdenliveTests::getAssetsServiceIds(doc, QStringLiteral("filter"));

        CHECK(filters == QStringList({"audiolevel", "avfilter.fieldorder", "panner"}));

        QStringList transitions = KdenliveTests::getAssetsServiceIds(doc, QStringLiteral("transition"));
        CHECK(transitions == QStringList{"frei0r.cairoblend", "luma", "mix"});

        qDebug() << filters;
        qDebug() << transitions;
    }

    SECTION("Check built-in luma detection")
    {
        CHECK(KdenliveTests::isMltBuildInLuma(QStringLiteral("luma05.pgm")));
        CHECK_FALSE(KdenliveTests::isMltBuildInLuma(QStringLiteral("luma05.png")));
        CHECK_FALSE(KdenliveTests::isMltBuildInLuma(QStringLiteral("my-luma05.pgm")));
        CHECK_FALSE(KdenliveTests::isMltBuildInLuma(QStringLiteral("luma87.pgm")));
    }
}

TEST_CASE("Missing project items", "[DocumentChecker]")
{
    QString path = sourcesPath + "/dataset/missing-proxy.kdenlive";

    SECTION("Missing proxy detection")
    {
        QDomDocument doc;
        Xml::docContentFromFile(doc, path, false);
        DocumentChecker d(QUrl::fromLocalFile(path), doc);
        d.hasErrorInProject();
        QMap<DocumentChecker::MissingType, int> results = d.getCheckResults();
        if (results.contains(DocumentChecker::MissingType::Clip)) {
            qDebug() << "::: MISSING CLIP: " << results.value(DocumentChecker::MissingType::Clip);
        }
        CHECK_FALSE(results.contains(DocumentChecker::MissingType::Clip));
        CHECK(results.contains(DocumentChecker::MissingType::Proxy));
        CHECK(results.value(DocumentChecker::MissingType::Proxy) == 1);
    }
}

TEST_CASE("Nested XML properties can be removed", "[DocumentChecker]")
{
    // Regression: removeMetaProperties looped forever when a meta property
    // was nested below the producer (e.g. inside a filter), because
    // QDomNode::removeChild only removes direct children and the retry
    // index never advanced. removeXmlProperty silently kept such
    // properties for the same reason.
    QDomDocument doc;
    REQUIRE(doc.setContent(QStringLiteral("<mlt><producer id=\"p\">"
                                          "<property name=\"resource\">clip.mp4</property>"
                                          "<property name=\"meta.media.width\">1920</property>"
                                          "<filter><property name=\"meta.media.height\">1080</property>"
                                          "<property name=\"mute_on_pause\">1</property></filter>"
                                          "</producer></mlt>")));
    QDomElement producer = doc.elementsByTagName(QStringLiteral("producer")).at(0).toElement();
    REQUIRE_FALSE(producer.isNull());
    Xml::removeMetaProperties(producer);
    CHECK_FALSE(Xml::hasXmlProperty(producer, QStringLiteral("meta.media.width")));
    CHECK_FALSE(Xml::hasXmlProperty(producer, QStringLiteral("meta.media.height")));
    CHECK(Xml::hasXmlProperty(producer, QStringLiteral("resource")));
    Xml::removeXmlProperty(producer, QStringLiteral("mute_on_pause"));
    CHECK_FALSE(Xml::hasXmlProperty(producer, QStringLiteral("mute_on_pause")));
}
