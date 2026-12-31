#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes do auto_captions (só stdlib; whisper falso injetado)."""

import json
import os
import sys
import tempfile
import types
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import auto_captions as ac


class NormalizeTest(unittest.TestCase):
    def test_basic_and_srt(self):
        segs, warns = ac.normalize_segments([
            {"start": 0.0, "end": 2.4, "text": "  Olá,   mundo. "},
            {"start": 2.4, "end": 2.5, "text": "Curto"},
            {"start": 5.0, "end": 6.0, "text": "   "},
        ])
        self.assertEqual(warns, [])
        self.assertEqual(len(segs), 2)
        self.assertEqual(segs[0]["text"], "Olá, mundo.")
        self.assertGreaterEqual(segs[1]["end"] - segs[1]["start"], 0.8)
        srt = ac.render_srt(segs)
        self.assertIn("1\n00:00:00,000 --> 00:00:02,400\nOlá, mundo.", srt)

    def test_overlap_and_offset(self):
        segs, _ = ac.normalize_segments([
            {"start": 0.0, "end": 3.0, "text": "um"},
            {"start": 2.0, "end": 4.0, "text": "dois"},
        ], offset=10.0)
        self.assertEqual(segs[0]["start"], 10.0)
        self.assertLessEqual(segs[0]["end"], segs[1]["start"])

    def test_long_segment_splits_proportionally(self):
        text = " ".join(["palavra"] * 40)
        segs, _ = ac.normalize_segments(
            [{"start": 0.0, "end": 20.0, "text": text}],
            max_line_width=20, max_line_count=2, max_duration=7.0)
        self.assertGreater(len(segs), 1)
        self.assertTrue(all(s.get("split_method") == "proportional"
                            for s in segs))
        self.assertEqual(" ".join(s["text"] for s in segs), text)

    def test_word_timestamps_split(self):
        words = [{"word": f" w{i}", "start": float(i), "end": float(i) + 0.9}
                 for i in range(10)]
        segs, _ = ac.normalize_segments(
            [{"start": 0.0, "end": 10.0,
              "text": " ".join(f"w{i}" for i in range(10)), "words": words}],
            max_line_width=10, max_line_count=1, max_duration=7.0)
        self.assertGreater(len(segs), 1)
        self.assertTrue(all(s.get("split_method") == "word-timestamps"
                            for s in segs))

    def test_timestamp_format(self):
        self.assertEqual(ac.format_timestamp(3661.234), "01:01:01,234")
        self.assertEqual(ac.format_timestamp(0), "00:00:00,000")


class CliTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.media = os.path.join(self.tmp.name, "clip.mp4")
        with open(self.media, "wb") as fh:
            fh.write(b"fake")
        self.srt = os.path.join(self.tmp.name, "clip.srt")
        self.plan = os.path.join(self.tmp.name, "clip.plan.json")

    def test_fallback_honesto_sem_backend(self):
        # Força um backend que não existe neste ambiente de teste via
        # monkeypatch da detecção: nenhum utilizável.
        original = ac.detect_backends
        ac.detect_backends = lambda model_path="": [
            {"backend": "openai-whisper", "kind": "python-module",
             "available": False, "detail": "não instalado"}]
        try:
            code = ac.main(["--input", self.media, "--output", self.srt,
                            "--plan", self.plan])
        finally:
            ac.detect_backends = original
        self.assertEqual(code, ac.EXIT_NO_BACKEND)
        self.assertFalse(os.path.exists(self.srt))  # nada inventado
        with open(self.plan, encoding="utf-8") as fh:
            plan = json.load(fh)
        self.assertEqual(plan["status"], "blocked")
        self.assertIn("pip install", plan["reason"])

    def test_whisper_falso_gera_srt_e_plano(self):
        fake = types.ModuleType("whisper")

        class FakeModel:
            def transcribe(self, path, **kwargs):
                return {"language": "pt", "segments": [
                    {"start": 0.0, "end": 2.0, "text": "Olá, mundo."},
                    {"start": 2.0, "end": 4.5, "text": "Isso é um teste."},
                ]}

        fake.load_model = lambda name, device=None: FakeModel()
        sys.modules["whisper"] = fake
        self.addCleanup(sys.modules.pop, "whisper", None)
        code = ac.main(["--input", self.media, "--output", self.srt,
                        "--plan", self.plan, "--language", "pt"])
        self.assertEqual(code, ac.EXIT_OK)
        with open(self.srt, encoding="utf-8") as fh:
            self.assertIn("Olá, mundo.", fh.read())
        with open(self.plan, encoding="utf-8") as fh:
            plan = json.load(fh)
        self.assertEqual(plan["status"], "ok")
        self.assertEqual(plan["backend"], "openai-whisper")
        self.assertEqual(plan["language_detected"], "pt")
        self.assertEqual(plan["segment_count"], 2)

    def test_key_value_style_and_missing_input(self):
        self.assertEqual(ac.main(["input=/nao/existe.mp4"]), ac.EXIT_USAGE)


if __name__ == "__main__":
    unittest.main()
