# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Silence-cut script against synthetic media (ffmpeg lavfi).

Ground truth is the layout used to synthesise each file, so segment
boundaries are checked against known times with a tolerance for encoder/
detector granularity (0.15 s), never against the script's own output.
"""

import tempfile
import unittest
from pathlib import Path

from support import (FFMPEG, REFERENCE_SCRIPTS, make_moving_box_mp4,
                     make_tone_silence_wav, media_duration, probe,
                     run_script)

SCRIPT = REFERENCE_SCRIPTS / "silence_cut.py"
TOL = 0.15
NO_PAD = {"pad_before_s": 0, "pad_after_s": 0, "min_segment_s": 0}


@unittest.skipUnless(FFMPEG, "ffmpeg not on PATH")
class SilenceCutBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mcplive-silence-")
        cls.dir = Path(cls.tmp.name)
        # tone 0-1 | silence 1-2 | tone 2-3 | silence 3-3.5 | tone 3.5-4.5
        cls.basic = make_tone_silence_wav(
            cls.dir / "basic.wav",
            [("tone", 1), ("silence", 1), ("tone", 1),
             ("silence", 0.5), ("tone", 1)])
        cls.all_silence = make_tone_silence_wav(
            cls.dir / "all_silence.wav", [("silence", 2)])
        cls.no_silence = make_tone_silence_wav(
            cls.dir / "no_silence.wav", [("tone", 2)])
        cls.leading_trailing = make_tone_silence_wav(
            cls.dir / "edges.wav",
            [("silence", 1), ("tone", 1), ("silence", 1)])
        # loud 0-1 | quiet (~-48 dB peak) 1-2 | loud 2-3
        cls.quiet_middle = make_tone_silence_wav(
            cls.dir / "quiet.wav",
            [("tone", 1), ("quiet", 1), ("tone", 1)])
        cls.video = make_moving_box_mp4(cls.dir / "video.mp4", seconds=2)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cut(self, media, **params):
        merged = dict(NO_PAD, **params)
        result = run_script(SCRIPT, media, merged)
        self.assertTrue(result.ok,
                        f"script failed: {result.error_type}: "
                        f"{result.error_message}\n{result.stderr}")
        return result.output

    def assertSegments(self, output, expected):
        segments = output["segments"]
        self.assertEqual(len(segments), len(expected),
                         f"segments={segments}, expected {expected}")
        for seg, (start, end) in zip(segments, expected):
            self.assertAlmostEqual(seg["start"], start, delta=TOL)
            self.assertAlmostEqual(seg["end"], end, delta=TOL)
            self.assertLess(seg["start"], seg["end"])


class TestSyntheticMedia(SilenceCutBase):
    def test_generated_wav_has_expected_duration(self):
        self.assertAlmostEqual(media_duration(self.basic), 4.5, delta=0.1)

    def test_generated_mp4_has_audio_and_video(self):
        kinds = {s["codec_type"] for s in probe(self.video)["streams"]}
        self.assertEqual(kinds, {"audio", "video"})


class TestSilenceCut(SilenceCutBase):
    def test_cuts_known_silences(self):
        out = self.run_cut(self.basic, min_silence_s=0.3)
        self.assertSegments(out, [(0, 1), (2, 3), (3.5, 4.5)])
        self.assertEqual(len(out["removed"]), 2)

    def test_min_silence_keeps_short_gaps(self):
        # The 0.5 s gap survives when min_silence_s=0.8; the 1 s gap is cut.
        out = self.run_cut(self.basic, min_silence_s=0.8)
        self.assertSegments(out, [(0, 1), (2, 4.5)])

    def test_padding_expands_segments(self):
        out = self.run_cut(self.basic, min_silence_s=0.3,
                           pad_before_s=0.2, pad_after_s=0.2)
        self.assertSegments(out, [(0, 1.2), (1.8, 3.2), (3.3, 4.5)])

    def test_overlapping_pads_merge_segments(self):
        # 0.5 s gap + 0.3 s pad each side => pads overlap, segments merge.
        out = self.run_cut(self.basic, min_silence_s=0.3,
                           pad_before_s=0.3, pad_after_s=0.3)
        self.assertSegments(out, [(0, 1.3), (1.7, 4.5)])

    def test_all_silence_keeps_nothing(self):
        out = self.run_cut(self.all_silence)
        self.assertEqual(out["segments"], [])
        self.assertEqual(len(out["removed"]), 1)

    def test_no_silence_keeps_everything(self):
        out = self.run_cut(self.no_silence)
        self.assertSegments(out, [(0, 2)])
        self.assertEqual(out["removed"], [])

    def test_leading_and_trailing_silence(self):
        out = self.run_cut(self.leading_trailing)
        self.assertSegments(out, [(1, 2)])

    def test_threshold_decides_what_counts_as_silence(self):
        # Middle section peaks near -48 dB: silence at threshold -40, audio at -60.
        out = self.run_cut(self.quiet_middle, threshold_db=-40)
        self.assertSegments(out, [(0, 1), (2, 3)])
        out = self.run_cut(self.quiet_middle, threshold_db=-60)
        self.assertSegments(out, [(0, 3)])

    def test_min_segment_drops_short_blips(self):
        blip = make_tone_silence_wav(
            self.dir / "blip.wav",
            [("tone", 1), ("silence", 1), ("tone", 0.1), ("silence", 1)])
        out = self.run_cut(blip, min_segment_s=0.5)
        self.assertSegments(out, [(0, 1)])

    def test_defaults_from_manifest_are_usable(self):
        result = run_script(SCRIPT, self.basic, {})
        self.assertTrue(result.ok, result.stderr)
        self.assertEqual(result.output["params"]["threshold_db"], -40.0)

    def test_works_on_video_with_audio_track(self):
        out = self.run_cut(self.video)
        self.assertSegments(out, [(0, 2)])


class TestSilenceCutErrors(SilenceCutBase):
    def assertScriptError(self, result, error_type):
        self.assertFalse(result.ok)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.error_type, error_type)
        self.assertIn("Traceback (most recent call last):",
                      result.traceback_text)

    def test_missing_input_file(self):
        result = run_script(SCRIPT, self.dir / "nope.wav", {})
        self.assertScriptError(result, "FileNotFoundError")

    def test_corrupt_input_file(self):
        corrupt = self.dir / "corrupt.wav"
        corrupt.write_bytes(b"this is not audio at all" * 10)
        result = run_script(SCRIPT, corrupt, {})
        self.assertFalse(result.ok)
        self.assertIn(result.error_type, ("RuntimeError", "ValueError"))

    def test_parameter_out_of_range(self):
        result = run_script(SCRIPT, self.basic, {"threshold_db": 10})
        self.assertScriptError(result, "ValueError")
        self.assertIn("threshold_db", result.error_message)

    def test_negative_padding_rejected(self):
        result = run_script(SCRIPT, self.basic, {"pad_before_s": -1})
        self.assertScriptError(result, "ValueError")

    def test_unknown_parameter_rejected(self):
        result = run_script(SCRIPT, self.basic, {"loudness": 3})
        self.assertScriptError(result, "ValueError")
        self.assertIn("loudness", result.error_message)

    def test_wrong_parameter_type_rejected(self):
        result = run_script(SCRIPT, self.basic, {"threshold_db": "loud"})
        self.assertScriptError(result, "ValueError")


if __name__ == "__main__":
    unittest.main()
