#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Unit tests for split_scenes.py pure helpers (no ffmpeg needed).

Run with:  python3 -m unittest test_split_scenes -v
"""

import unittest

from split_scenes import (
    Cut,
    SplitScenesError,
    build_scenes,
    parse_scene_metadata,
    scene_filename,
)

SAMPLE_METADATA = """\
frame:0    pts:0       pts_time:0
lavfi.scene_score=0.000000
frame:48   pts:12288   pts_time:2.000000
lavfi.scene_score=0.913254
frame:49   pts:12544   pts_time:2.041667
some.other_key=ignored
frame:120  pts:30720   pts_time:5.000000
lavfi.scene_score=0.500000
"""


class ParseSceneMetadataTest(unittest.TestCase):
    def test_parses_cuts_in_order(self):
        cuts = parse_scene_metadata(SAMPLE_METADATA)
        self.assertEqual(
            cuts,
            [Cut(0.0, 0.0), Cut(2.0, 0.913254), Cut(5.0, 0.5)])

    def test_empty_input(self):
        self.assertEqual(parse_scene_metadata(""), [])

    def test_score_without_frame_header_is_ignored(self):
        self.assertEqual(parse_scene_metadata("lavfi.scene_score=0.9\n"), [])


class BuildScenesTest(unittest.TestCase):
    def test_no_cuts_is_one_scene(self):
        scenes = build_scenes([], duration=10.0)
        self.assertEqual(len(scenes), 1)
        self.assertEqual((scenes[0].start, scenes[0].end), (0.0, 10.0))
        self.assertIsNone(scenes[0].score)

    def test_basic_split_is_gapless(self):
        scenes = build_scenes([Cut(2.0, 0.9), Cut(5.0, 0.5)], duration=8.0)
        self.assertEqual(
            [(s.index, s.start, s.end) for s in scenes],
            [(1, 0.0, 2.0), (2, 2.0, 5.0), (3, 5.0, 8.0)])
        self.assertEqual([s.score for s in scenes], [None, 0.9, 0.5])
        self.assertAlmostEqual(sum(s.duration for s in scenes), 8.0)

    def test_cuts_at_edges_are_dropped(self):
        scenes = build_scenes(
            [Cut(0.0, 1.0), Cut(8.0, 1.0), Cut(9.0, 1.0)], duration=8.0)
        self.assertEqual(len(scenes), 1)

    def test_min_duration_merges_short_scenes(self):
        cuts = [Cut(2.0, 0.9), Cut(2.4, 0.8), Cut(6.0, 0.7)]
        scenes = build_scenes(cuts, duration=8.0, min_scene_duration=1.0)
        self.assertEqual(
            [(s.start, s.end) for s in scenes],
            [(0.0, 2.0), (2.0, 6.0), (6.0, 8.0)])

    def test_min_duration_merges_short_tail(self):
        scenes = build_scenes(
            [Cut(4.0, 0.9), Cut(7.8, 0.9)], duration=8.0,
            min_scene_duration=1.0)
        self.assertEqual(
            [(s.start, s.end) for s in scenes], [(0.0, 4.0), (4.0, 8.0)])

    def test_unsorted_and_duplicate_cuts(self):
        cuts = [Cut(5.0, 0.5), Cut(2.0, 0.9), Cut(2.0, 0.9)]
        scenes = build_scenes(cuts, duration=8.0)
        self.assertEqual(
            [(s.start, s.end) for s in scenes],
            [(0.0, 2.0), (2.0, 5.0), (5.0, 8.0)])

    def test_non_positive_duration_raises(self):
        with self.assertRaises(SplitScenesError):
            build_scenes([], duration=0.0)


class SceneFilenameTest(unittest.TestCase):
    def test_padding(self):
        self.assertEqual(scene_filename("scene", 1, 9, "mp4"), "scene_001.mp4")
        self.assertEqual(
            scene_filename("take", 12, 1234, ".mkv"), "take_0012.mkv")


if __name__ == "__main__":
    unittest.main()
