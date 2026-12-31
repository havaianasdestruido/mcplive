"""Regressões de estabilidade a05 (limites SRT/VTT, validador, CLI)."""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(HERE))
import type_b1  # noqa: E402

DEMO = HERE / "examples" / "demo.mp4"


def cli(*args):
    p = subprocess.run([sys.executable, str(HERE / "type_b1.py"), *args],
                       capture_output=True, text=True, timeout=120)
    return p.returncode, json.loads(p.stdout)


class TestParseLimits(unittest.TestCase):
    def test_hour_over_99_and_bad_minutes(self):
        cues = type_b1.parse_srt(
            "1\n100:00:00,000 --> 100:00:02,000\nlonge\n\n"
            "2\n00:99:00,000 --> 00:99:02,000\ninvalida\n")
        self.assertEqual(len(cues), 1)
        self.assertEqual(cues[0]["start"], 360000.0)

    def test_vtt_note_style_settings(self):
        cues = type_b1.parse_srt(
            "WEBVTT\n\nNOTE nota\n\nSTYLE\n::cue{}\n\n"
            "id1\n00:00.500 --> 00:02.000 align:center\nOla\n")
        self.assertEqual(cues, [{"start": 0.5, "end": 2.0, "text": "Ola"}])

    def test_ass_tiny_cue_and_title_newline(self):
        with tempfile.TemporaryDirectory() as d:
            ass = Path(d) / "x.ass"
            type_b1.write_ass([{"start": 1.001, "end": 1.004, "text": "oi"}],
                              str(ass), 320, 180, "T\nDialogue: injetado")
            text = ass.read_text()
            self.assertIn("Title: T Dialogue: injetado", text)
            cues = type_b1.parse_ass_dialogues(str(ass))
            self.assertGreater(cues[0]["end"], cues[0]["start"])


class TestValidatorHostile(unittest.TestCase):
    def _validate(self, xml):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "x.kdenlive"
            p.write_text(xml)
            return type_b1.validate_project(str(p))

    def test_subtitles_list_not_a_list(self):
        r = self._validate(
            '<mlt producer="main_bin"><profile width="320" height="180"'
            ' frame_rate_num="25" frame_rate_den="1"/><playlist id="main_bin"/>'
            '<tractor id="t"><property name="kdenlive:uuid">{x}</property>'
            '<property name="kdenlive:sequenceproperties.subtitlesList">'
            '{"file":"a.ass"}</property></tractor>'
            '<tractor id="p"><property name="kdenlive:projectTractor">1'
            '</property></tractor></mlt>')
        self.assertFalse(r["valid"])

    def test_profile_unicode_digit(self):
        r = self._validate(
            '<mlt producer="main_bin"><profile width="²" height="180"'
            ' frame_rate_num="25" frame_rate_den="1"/>'
            '<playlist id="main_bin"/></mlt>')
        self.assertFalse(r["valid"])


class TestCliGuards(unittest.TestCase):
    def test_output_cannot_be_input(self):
        code, payload = cli("legenda", "--input", str(DEMO),
                            "--srt", str(HERE / "examples" / "demo.srt"),
                            "--output", str(DEMO), "--json")
        self.assertEqual(code, 2)
        self.assertIn("destruiria", payload["error"])

    def test_cortes_rejects_nan_and_bad_threshold(self):
        with tempfile.TemporaryDirectory() as d:
            out = str(Path(d) / "c.kdenlive")
            code, _ = cli("cortes", "--input", str(DEMO), "--output", out,
                          "--cuts", "nan,2", "--json")
            self.assertEqual(code, 2)
            code, _ = cli("cortes", "--input", str(DEMO), "--output", out,
                          "--threshold", "2", "--json")
            self.assertEqual(code, 2)


if __name__ == "__main__":
    unittest.main()
