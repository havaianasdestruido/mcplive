/*
    SPDX-FileCopyrightText: 2022 Jean-Baptiste Mardelle <jb@kdenlive.org>
    SPDX-FileCopyrightText: 2017 Nicolas Carion <french.ebook.lover@gmail.com>
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/
#include "test_utils.hpp"
// test specific headers
#include "timeline2/model/snapmodel.hpp"
#include <climits>

TEST_CASE("Snap points model test", "[SnapModel]")
{
    SnapModel snap;

    SECTION("Basic test")
    {
        // empty
        REQUIRE(snap.getClosestPoint(0) == -1);
        REQUIRE(snap.getClosestPoint(10) == -1);

        snap.addPoint(10);
        REQUIRE(snap.getClosestPoint(0) == 10);
        REQUIRE(snap.getClosestPoint(10) == 10);
        REQUIRE(snap.getClosestPoint(11) == 10);
        REQUIRE(snap.getClosestPoint(9) == 10);
        REQUIRE(snap.getClosestPoint(999) == 10);

        snap.addPoint(10);
        REQUIRE(snap.getClosestPoint(0) == 10);
        REQUIRE(snap.getClosestPoint(10) == 10);
        REQUIRE(snap.getClosestPoint(11) == 10);
        REQUIRE(snap.getClosestPoint(9) == 10);
        REQUIRE(snap.getClosestPoint(999) == 10);

        snap.addPoint(15);
        REQUIRE(snap.getClosestPoint(0) == 10);
        REQUIRE(snap.getClosestPoint(10) == 10);
        REQUIRE(snap.getClosestPoint(11) == 10);
        REQUIRE(snap.getClosestPoint(9) == 10);
        REQUIRE(snap.getClosestPoint(12) == 10);
        REQUIRE(snap.getClosestPoint(13) == 15);
        REQUIRE(snap.getClosestPoint(15) == 15);
        REQUIRE(snap.getClosestPoint(16) == 15);
        REQUIRE(snap.getClosestPoint(999) == 15);

        snap.removePoint(10);
        REQUIRE(snap.getClosestPoint(0) == 10);
        REQUIRE(snap.getClosestPoint(10) == 10);
        REQUIRE(snap.getClosestPoint(11) == 10);
        REQUIRE(snap.getClosestPoint(9) == 10);
        REQUIRE(snap.getClosestPoint(12) == 10);
        REQUIRE(snap.getClosestPoint(13) == 15);
        REQUIRE(snap.getClosestPoint(15) == 15);
        REQUIRE(snap.getClosestPoint(16) == 15);
        REQUIRE(snap.getClosestPoint(999) == 15);

        snap.removePoint(10);
        REQUIRE(snap.getClosestPoint(0) == 15);
        REQUIRE(snap.getClosestPoint(10) == 15);
        REQUIRE(snap.getClosestPoint(11) == 15);
        REQUIRE(snap.getClosestPoint(9) == 15);
        REQUIRE(snap.getClosestPoint(12) == 15);
        REQUIRE(snap.getClosestPoint(13) == 15);
        REQUIRE(snap.getClosestPoint(15) == 15);
        REQUIRE(snap.getClosestPoint(16) == 15);
        REQUIRE(snap.getClosestPoint(999) == 15);

        snap.removePoint(15);
        REQUIRE(snap.getClosestPoint(0) == -1);
        REQUIRE(snap.getClosestPoint(10) == -1);
        REQUIRE(snap.getClosestPoint(11) == -1);
        REQUIRE(snap.getClosestPoint(9) == -1);
        REQUIRE(snap.getClosestPoint(12) == -1);
        REQUIRE(snap.getClosestPoint(13) == -1);
        REQUIRE(snap.getClosestPoint(15) == -1);
        REQUIRE(snap.getClosestPoint(16) == -1);
        REQUIRE(snap.getClosestPoint(999) == -1);
    }

    SECTION("Snappoint Ignoring")
    {
        REQUIRE(snap.getClosestPoint(0) == -1);
        REQUIRE(snap.getClosestPoint(10) == -1);

        snap.addPoint(10);
        snap.addPoint(10);
        auto state = [&]() {
            REQUIRE(snap.getClosestPoint(0) == 10);
            REQUIRE(snap.getClosestPoint(10) == 10);
            REQUIRE(snap.getClosestPoint(11) == 10);
            REQUIRE(snap.getClosestPoint(9) == 10);
            REQUIRE(snap.getClosestPoint(999) == 10);
        };
        state();

        snap.ignore({10});
        state();

        snap.ignore({10});
        REQUIRE(snap.getClosestPoint(0) == -1);
        REQUIRE(snap.getClosestPoint(10) == -1);
        snap.unIgnore();
        state();

        snap.addPoint(15);
        REQUIRE(snap.getClosestPoint(0) == 10);
        REQUIRE(snap.getClosestPoint(10) == 10);
        REQUIRE(snap.getClosestPoint(11) == 10);
        REQUIRE(snap.getClosestPoint(9) == 10);
        REQUIRE(snap.getClosestPoint(12) == 10);
        REQUIRE(snap.getClosestPoint(13) == 15);
        REQUIRE(snap.getClosestPoint(15) == 15);
        REQUIRE(snap.getClosestPoint(16) == 15);
        REQUIRE(snap.getClosestPoint(999) == 15);

        snap.ignore({15});
        state();
        snap.removePoint(10);
        state();
        snap.removePoint(10);
        REQUIRE(snap.getClosestPoint(0) == -1);
        REQUIRE(snap.getClosestPoint(10) == -1);

        snap.unIgnore();
        REQUIRE(snap.getClosestPoint(0) == 15);
        REQUIRE(snap.getClosestPoint(10) == 15);
        REQUIRE(snap.getClosestPoint(11) == 15);
        REQUIRE(snap.getClosestPoint(9) == 15);
        REQUIRE(snap.getClosestPoint(999) == 15);
    }
    SECTION("Ignoring absent points creates no phantom snap point")
    {
        SnapModel snap2;
        snap2.addPoint(100);
        snap2.ignore({100, 200, 200});
        snap2.unIgnore();
        REQUIRE(snap2._snaps().count(200) == 0);
        REQUIRE(snap2._snaps().at(100) == 1);
    }

    SECTION("Extreme positions do not overflow")
    {
        SnapModel snap3;
        snap3.addPoint(5);
        REQUIRE(snap3.getNextPoint(INT_MAX) == INT_MAX);
        REQUIRE(snap3.getClosestPoint(INT_MIN) == 5);
        (void)snap3.proposeSize(INT_MAX - 10, INT_MAX, 100, true, 10);
        (void)snap3.proposeSize(INT_MIN, INT_MIN + 10, INT_MAX, false, 10);
    }
}
