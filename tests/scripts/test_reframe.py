# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Reframe-follow script: crop maths against known subject positions.

Subject positions are synthetic (the moving box from support.py: centre
x = 30 + 50*t, y = 120 in a 320x240 frame, also rendered to a real mp4 to
prove the fixture media matches the numbers fed to the script). The real
script will get positions from a Fase 15 model; the crop contract —
inside the frame, aspect honoured, subject inside the crop, smoothing
lags but converges — is what is pinned here.
"""

import json
import tempfile
import unittest
from pathlib import Path

from support import FFMPEG, REFERENCE_SCRIPTS, make_moving_box_mp4, probe, run_script

SCRIPT = REFERENCE_SCRIPTS / "reframe_follow.py"
W, H = 320, 240


def moving_subject_frames(seconds=2.0, fps=10):
    return [{"t": round(i / fps, 3), "x": 30 + 50 * (i / fps), "y": 120}
            for i in range(int(seconds * fps) + 1)]


class ReframeBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mcplive-reframe-")
        cls.dir = Path(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_reframe(self, frames, width=W, height=H, **params):
        source = self.dir / "points.json"
        source.write_text(json.dumps(
            {"width": width, "height": height, "frames": frames}))
        result = run_script(SCRIPT, source, params)
        self.assertTrue(result.ok,
                        f"script failed: {result.error_type}: "
                        f"{result.error_message}\n{result.stderr}")
        return result.output["crops"]


class TestReframe(ReframeBase):
    def assertCropSane(self, crop, aspect, width=W, height=H):
        self.assertGreaterEqual(crop["x"], 0)
        self.assertGreaterEqual(crop["y"], 0)
        self.assertLessEqual(crop["x"] + crop["w"], width)
        self.assertLessEqual(crop["y"] + crop["h"], height)
        self.assertAlmostEqual(crop["w"] / crop["h"], aspect, delta=0.02)

    def test_vertical_crop_follows_moving_subject(self):
        frames = moving_subject_frames()
        crops = self.run_reframe(frames, target_aspect="9:16", smoothing=0)
        self.assertEqual(len(crops), len(frames))
        for crop, frame in zip(crops, frames):
            self.assertCropSane(crop, 9 / 16)
            self.assertLessEqual(crop["x"], frame["x"])
            self.assertGreaterEqual(crop["x"] + crop["w"], frame["x"])
        # Subject moved right => crop window moved right.
        self.assertGreater(crops[-1]["x"], crops[0]["x"])

    def test_square_and_landscape_aspects(self):
        frames = moving_subject_frames()
        for aspect, ratio in (("1:1", 1.0), ("4:5", 4 / 5), ("16:9", 16 / 9)):
            with self.subTest(aspect=aspect):
                crops = self.run_reframe(frames, target_aspect=aspect,
                                         smoothing=0)
                for crop in crops:
                    self.assertCropSane(crop, ratio)

    def test_subject_at_corners_is_clamped_inside_frame(self):
        frames = [{"t": 0, "x": 0, "y": 0},
                  {"t": 0.1, "x": W, "y": H},
                  {"t": 0.2, "x": -50, "y": 9999}]
        crops = self.run_reframe(frames, smoothing=0)
        for crop in crops:
            self.assertCropSane(crop, 9 / 16)
        self.assertEqual((crops[0]["x"], crops[0]["y"]), (0, 0))

    def test_smoothing_lags_then_converges(self):
        # Subject jumps from x=60 to x=240 and stays; with smoothing the
        # crop centre approaches it monotonically without overshooting.
        frames = ([{"t": 0, "x": 60, "y": 120}] +
                  [{"t": i / 10, "x": 240, "y": 120} for i in range(1, 40)])
        crops = self.run_reframe(frames, smoothing=0.8)
        centres = [c["x"] + c["w"] / 2 for c in crops]
        self.assertEqual(centres, sorted(centres))       # monotonic
        self.assertLess(centres[1], 240)                  # lags the jump
        self.assertAlmostEqual(centres[-1], 240, delta=5)  # converges

    def test_no_smoothing_tracks_immediately(self):
        frames = [{"t": 0, "x": 60, "y": 120}, {"t": 0.1, "x": 240, "y": 120}]
        crops = self.run_reframe(frames, smoothing=0)
        self.assertAlmostEqual(crops[1]["x"] + crops[1]["w"] / 2, 240, delta=2)

    def test_zoom_shrinks_crop_keeping_aspect(self):
        frames = moving_subject_frames()
        wide = self.run_reframe(frames, zoom=1, smoothing=0)[0]
        tight = self.run_reframe(frames, zoom=2, smoothing=0)[0]
        self.assertLess(tight["w"], wide["w"])
        self.assertAlmostEqual(tight["w"], wide["w"] / 2, delta=2)
        self.assertCropSane(tight, 9 / 16)

    def test_hand_subject_accepted(self):
        crops = self.run_reframe(moving_subject_frames(), subject="hand")
        self.assertTrue(crops)

    @unittest.skipUnless(FFMPEG, "ffmpeg not on PATH")
    def test_synthetic_video_matches_subject_track(self):
        # The rendered fixture really is 320x240, the size the points use.
        video = make_moving_box_mp4(self.dir / "box.mp4", seconds=2,
                                    width=W, height=H)
        stream = next(s for s in probe(video)["streams"]
                      if s["codec_type"] == "video")
        self.assertEqual((stream["width"], stream["height"]), (W, H))


class TestReframeErrors(ReframeBase):
    def run_bad(self, payload, **params):
        source = self.dir / "bad.json"
        source.write_text(payload if isinstance(payload, str)
                          else json.dumps(payload))
        return run_script(SCRIPT, source, params)

    def test_unknown_aspect_rejected(self):
        result = self.run_bad({"width": W, "height": H,
                               "frames": moving_subject_frames()},
                              target_aspect="21:9")
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "ValueError")
        self.assertIn("Traceback", result.traceback_text)

    def test_smoothing_out_of_range_rejected(self):
        result = self.run_bad({"width": W, "height": H,
                               "frames": moving_subject_frames()},
                              smoothing=1.5)
        self.assertEqual(result.error_type, "ValueError")

    def test_empty_frames_rejected(self):
        result = self.run_bad({"width": W, "height": H, "frames": []})
        self.assertEqual(result.error_type, "ValueError")

    def test_malformed_json_input(self):
        result = self.run_bad("{not json")
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "JSONDecodeError")
        self.assertIn("Traceback", result.traceback_text)

    def test_missing_input_file(self):
        result = run_script(SCRIPT, self.dir / "nope.json", {})
        self.assertEqual(result.error_type, "FileNotFoundError")


if __name__ == "__main__":
    unittest.main()
