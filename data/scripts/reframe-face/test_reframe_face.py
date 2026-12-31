#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 MCPLive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Tests for reframe_face.py. No OpenCV needed: detection is fed through
--detections-json fixtures, and the geometry/smoothing core is pure.

Run: python3 -m unittest test_reframe_face.py -v
"""

import json
import tempfile
import unittest
from pathlib import Path

import reframe_face as rf


def args(**overrides):
    parsed = rf.build_parser().parse_args(["--detections-json", "x.json"])
    for key, value in overrides.items():
        setattr(parsed, key, value)
    return parsed


def detections(frames, width=1920, height=1080, fps=30):
    return {"width": width, "height": height, "fps": fps, "frames": frames}


def face_at(cx, cy=400, w=200, h=260, conf=0.95):
    return {"x": cx - w / 2, "y": cy - h / 2, "w": w, "h": h, "confidence": conf}


class TestGeometry(unittest.TestCase):
    def test_parse_aspect(self):
        self.assertAlmostEqual(rf.parse_aspect("9:16"), 0.5625)
        self.assertAlmostEqual(rf.parse_aspect("16/9"), 16 / 9)
        self.assertAlmostEqual(rf.parse_aspect("1"), 1.0)
        for bad in ("", "9:0", "-1:2", "abc"):
            with self.assertRaises(ValueError):
                rf.parse_aspect(bad)

    def test_crop_size_16x9_to_9x16(self):
        w, h = rf.crop_size(1920, 1080, 9 / 16)
        self.assertAlmostEqual(h, 1080)
        self.assertAlmostEqual(w, 607.5)
        w2, h2 = rf.crop_size(1920, 1080, 9 / 16, zoom=1.5)
        self.assertAlmostEqual(w2, 607.5 / 1.5)
        self.assertAlmostEqual(h2, 720)

    def test_crop_origin_centres_face_and_clamps_to_source(self):
        crop_w, crop_h = rf.crop_size(1920, 1080, 9 / 16)
        x, y = rf.crop_origin(rf.Face(860, 270, 200, 260), 1920, 1080,
                              crop_w, crop_h, margin=0.08, vertical_bias=0.42)
        self.assertAlmostEqual(x + crop_w / 2, 960, places=1)  # face centred
        self.assertEqual(y, 0.0)  # height-limited crop cannot move vertically
        # Face hard against the left edge: crop clamps at 0, never negative.
        x, _ = rf.crop_origin(rf.Face(0, 270, 200, 260), 1920, 1080,
                              crop_w, crop_h, margin=0.08, vertical_bias=0.42)
        self.assertEqual(x, 0.0)
        # No face: centred.
        x, y = rf.crop_origin(None, 1920, 1080, crop_w, crop_h, 0.08, 0.42)
        self.assertAlmostEqual(x, (1920 - crop_w) / 2)

    def test_margin_keeps_face_off_the_edge_when_room(self):
        # Zoomed crop in a tall source: margin must hold the face box at
        # least margin*crop away from the left edge when the source allows.
        crop_w, crop_h = rf.crop_size(1920, 1080, 1.0, zoom=2.0)  # 540x540
        face = rf.Face(900, 300, 200, 260)
        x, _ = rf.crop_origin(face, 1920, 1080, crop_w, crop_h,
                              margin=0.2, vertical_bias=0.42)
        self.assertGreaterEqual(face.x - x, 0.2 * crop_w - 0.01)
        self.assertGreaterEqual(x + crop_w - (face.x + face.w), 0.2 * crop_w - 0.01)

    def test_dest_rect_maps_crop_onto_project(self):
        crop_w, crop_h = rf.crop_size(1920, 1080, 9 / 16)
        rect = rf.dest_rect(457.0, 0.0, crop_w, crop_h, 1920, 1080, 1080, 1920)
        self.assertAlmostEqual(rect[2], 3413.33, places=1)   # scaled source w
        self.assertAlmostEqual(rect[3], 1920.0, places=1)
        self.assertAlmostEqual(rect[0], -812.44, places=1)   # crop left -> 0
        self.assertAlmostEqual(rect[0] + (457.0 + crop_w) * rect[2] / 1920, 1080, places=1)


class TestSmoothing(unittest.TestCase):
    def samples(self, centres):
        return [rf.Sample(frame=i * 6, time=i * 0.2,
                          face=rf.Face(cx - 100, 270, 200, 260))
                for i, cx in enumerate(centres)]

    def test_smoothing_reduces_jitter(self):
        jittery = [960, 1010, 910, 1010, 910, 1010, 910]
        raw = rf.smooth_samples(self.samples(jittery), 0.0, 0.0, 0.0)
        smooth = rf.smooth_samples(self.samples(jittery), 0.85, 0.0, 0.0)
        raw_travel = sum(abs(b[0] - a[0]) for a, b in zip(raw, raw[1:]))
        smooth_travel = sum(abs(b[0] - a[0]) for a, b in zip(smooth, smooth[1:]))
        self.assertLess(smooth_travel, raw_travel * 0.6)

    def test_max_pan_speed_caps_movement(self):
        out = rf.smooth_samples(self.samples([400, 1600]), 0.0,
                                max_pan_speed=100.0, deadzone=0.0)
        self.assertAlmostEqual(out[1][0] - out[0][0], 20.0, places=5)  # 100px/s * 0.2s

    def test_hold_then_fallback(self):
        samples = [rf.Sample(0, 0.0, rf.Face(860, 270, 200, 260)),
                   rf.Sample(6, 0.2, None),
                   rf.Sample(60, 2.0, None)]
        rf.apply_hold(samples, hold_seconds=1.0)
        self.assertEqual([s.source for s in samples],
                         ["face", "held", "fallback-center"])


class TestPipeline(unittest.TestCase):
    def run_main(self, payload, extra=()):
        with tempfile.TemporaryDirectory() as tmp:
            det = Path(tmp) / "det.json"
            out = Path(tmp) / "out.json"
            det.write_text(json.dumps(payload), encoding="utf-8")
            code = rf.main(["--detections-json", str(det), "-o", str(out), *extra])
            return code, json.loads(out.read_text(encoding="utf-8"))

    def test_follows_moving_face(self):
        frames = [{"frame": i * 6, "time": i * 0.2,
                   "faces": [face_at(500 + i * 60)]} for i in range(16)]
        code, result = self.run_main(detections(frames))
        self.assertEqual(code, 0)
        self.assertEqual(result["status"], "ok")
        self.assertEqual(result["coverage"]["ratio"], 1.0)
        self.assertEqual(result["target"], {"aspect": 0.5625, "width": 1080, "height": 1920})
        crops = [k["crop_rect"][0] for k in result["keyframes"]]
        self.assertGreater(crops[-1], crops[0] + 200)  # crop panned right with face
        for k in result["keyframes"]:
            self.assertEqual(k["source"], "face")
            self.assertEqual(len(k["rect"].split()), 5)
            self.assertTrue(k["rect"].endswith(" 1"))
            self.assertAlmostEqual(k["crop_rect"][2] / k["crop_rect"][3], 9 / 16, places=3)

    def test_no_face_is_honest_fallback(self):
        frames = [{"frame": i * 6, "time": i * 0.2, "faces": []} for i in range(5)]
        code, result = self.run_main(detections(frames))
        self.assertEqual(code, 0)
        self.assertEqual(result["status"], "fallback")
        self.assertEqual(len(result["keyframes"]), 1)
        self.assertEqual(result["keyframes"][0]["source"], "fallback-center")
        self.assertIsNone(result["keyframes"][0]["face"])
        self.assertTrue(any("centred crop" in w for w in result["warnings"]))
        # Centred: crop x is the middle of the source.
        self.assertAlmostEqual(result["keyframes"][0]["crop_rect"][0], (1920 - 607.5) / 2)

    def test_fallback_fail_exits_3_without_keyframes(self):
        frames = [{"frame": 0, "time": 0.0, "faces": []}]
        code, result = self.run_main(detections(frames), ["--fallback", "fail"])
        self.assertEqual(code, 3)
        self.assertEqual(result["status"], "error")
        self.assertEqual(result["keyframes"], [])

    def test_low_confidence_and_face_index(self):
        frames = [{"frame": 0, "time": 0.0,
                   "faces": [face_at(500, conf=0.4), face_at(1400, conf=0.9)]}]
        code, result = self.run_main(detections(frames))
        self.assertEqual(result["status"], "ok")  # 0.4 rejected, 0.9 kept
        self.assertAlmostEqual(result["keyframes"][0]["face"][0], 1300)

    def test_start_frame_offsets_keyframes(self):
        frames = [{"frame": 0, "time": 0.0, "faces": [face_at(960)]}]
        _, result = self.run_main(detections(frames), ["--start-frame", "375"])
        self.assertEqual(result["keyframes"][0]["frame"], 375)

    def test_validation_errors(self):
        self.assertEqual(rf.main([]), 2)
        self.assertEqual(rf.main(["--detections-json", "/nonexistent.json"]), 2)
        self.assertIsNotNone(rf.validate(args(smoothing=1.0)))
        self.assertIsNotNone(rf.validate(args(margin=0.5)))
        self.assertIsNotNone(rf.validate(args(aspect="banana")))


if __name__ == "__main__":
    unittest.main()
