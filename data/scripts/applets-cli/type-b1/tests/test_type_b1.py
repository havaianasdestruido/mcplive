#!/usr/bin/env python3
"""Testes do type_b1 (stdlib unittest). Mídia sintética via ffmpeg.

Rodar:  python3 -m unittest discover -s tests -v   (na pasta type-b1/)
Sem ffmpeg, os testes que geram mídia são pulados (skip), não fingidos.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))
import type_b1 as tb  # noqa: E402

FFMPEG = shutil.which("ffmpeg")


def run_cli(*argv):
    proc = subprocess.run([sys.executable,
                           os.path.join(os.path.dirname(__file__), "..", "type_b1.py"),
                           *argv], capture_output=True, text=True)
    return proc


class TestPure(unittest.TestCase):
    def test_parse_srt(self):
        cues = tb.parse_srt(
            "\ufeff1\r\n00:00:00,500 --> 00:00:02,000\r\nOlá <i>mundo</i>\r\n\r\n"
            "2\n00:00:02.500 --> 00:00:04.000\nSegunda linha\ncontinua\n")
        self.assertEqual(len(cues), 2)
        self.assertEqual(cues[0], {"start": 0.5, "end": 2.0, "text": "Olá mundo"})
        self.assertEqual(cues[1]["text"], "Segunda linha\ncontinua")

    def test_cuts_to_scenes_merges_short(self):
        scenes = tb.cuts_to_scenes([2.0, 2.2, 5.0], 8.0, min_scene=0.5)
        self.assertEqual(scenes, [{"start": 0.0, "end": 2.2},
                                  {"start": 2.2, "end": 5.0},
                                  {"start": 5.0, "end": 8.0}])

    def test_check_backends_shape(self):
        backends = tb.check_backends()
        self.assertEqual([b["backend"] for b in backends],
                         ["openai-whisper", "faster-whisper", "whisper.cpp", "vosk"])
        for b in backends:
            self.assertIn("available", b)

    def test_validate_missing_and_malformed(self):
        self.assertFalse(tb.validate_project("/nao/existe.kdenlive")["valid"])
        with tempfile.NamedTemporaryFile("w", suffix=".kdenlive", delete=False) as fh:
            fh.write("<mlt><oops")
            path = fh.name
        try:
            result = tb.validate_project(path)
            self.assertFalse(result["valid"])
            self.assertTrue(any("malformado" in e for e in result["errors"]))
        finally:
            os.unlink(path)


@unittest.skipUnless(FFMPEG, "ffmpeg ausente")
class TestProjects(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="type-b1-test-")
        cls.video = os.path.join(cls.tmp, "demo.mp4")
        # 3 cenas de cor sólida (2s cada) + tom de áudio: cortes em ~2s e ~4s
        subprocess.run(
            [FFMPEG, "-y", "-v", "error",
             "-f", "lavfi", "-i", "color=c=black:s=640x360:r=25:d=2",
             "-f", "lavfi", "-i", "color=c=white:s=640x360:r=25:d=2",
             "-f", "lavfi", "-i", "color=c=blue:s=640x360:r=25:d=2",
             "-f", "lavfi", "-i", "sine=frequency=440:d=6",
             "-filter_complex", "[0][1][2]concat=n=3:v=1:a=0[v]",
             "-map", "[v]", "-map", "3:a", "-c:v", "libx264",
             "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest", cls.video],
            check=True)
        cls.srt = os.path.join(cls.tmp, "demo.srt")
        with open(cls.srt, "w", encoding="utf-8") as fh:
            fh.write("1\n00:00:00,000 --> 00:00:02,000\nCena preta\n\n"
                     "2\n00:00:02,000 --> 00:00:04,000\nCena branca\n\n"
                     "3\n00:00:04,000 --> 00:00:06,000\nCena azul\n")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_legenda_from_srt(self):
        out = os.path.join(self.tmp, "legenda.kdenlive")
        proc = run_cli("legenda", "--input", self.video, "--srt", self.srt,
                       "--output", out, "--json")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertEqual(payload["cues"], 3)
        self.assertTrue(payload["validation"]["valid"], payload["validation"])
        self.assertTrue(os.path.isfile(out + ".ass"))
        cues = tb.parse_ass_dialogues(out + ".ass")
        self.assertEqual([c["text"] for c in cues],
                         ["Cena preta", "Cena branca", "Cena azul"])
        self.assertTrue(os.path.isfile(payload["subtitle_srt_review"]))

    def test_legenda_no_backend_no_srt_is_blocked_not_invented(self):
        if any(b["available"] for b in tb.check_backends()):
            self.skipTest("há backend instalado nesta máquina")
        out = os.path.join(self.tmp, "bloqueado.kdenlive")
        proc = run_cli("legenda", "--input", self.video, "--output", out, "--json")
        self.assertEqual(proc.returncode, 3, proc.stdout)
        payload = json.loads(proc.stdout)
        self.assertEqual(payload["status"], "blocked")
        self.assertFalse(os.path.exists(out))  # nada inventado

    def test_cortes_detects_scenes(self):
        out = os.path.join(self.tmp, "cortes.kdenlive")
        proc = run_cli("cortes", "--input", self.video, "--output", out,
                       "--threshold", "0.3", "--json")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["validation"]["valid"], payload["validation"])
        self.assertGreaterEqual(payload["scene_count"], 3, payload["scenes"])
        # cenas cobrem a duração sem buraco
        scenes = payload["scenes"]
        self.assertEqual(scenes[0]["start"], 0.0)
        for a, b in zip(scenes, scenes[1:]):
            self.assertAlmostEqual(a["end"], b["start"], places=3)

    def test_cortes_manual_and_validar_cli(self):
        out = os.path.join(self.tmp, "manual.kdenlive")
        proc = run_cli("cortes", "--input", self.video, "--output", out,
                       "--cuts", "2,4", "--json")
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertEqual(json.loads(proc.stdout)["scene_count"], 3)
        proc = run_cli("validar", "--project", out, "--json")
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertTrue(json.loads(proc.stdout)["validation"]["valid"])

    def test_help_and_check_json(self):
        proc = run_cli("--help")
        self.assertEqual(proc.returncode, 0)
        self.assertIn("legenda", proc.stdout)
        proc = run_cli("check", "--json")
        self.assertEqual(proc.returncode, 0)
        self.assertIn("backends", json.loads(proc.stdout))


if __name__ == "__main__":
    unittest.main()
