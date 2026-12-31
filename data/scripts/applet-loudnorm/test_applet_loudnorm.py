# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet applet-loudnorm: mídia gerada com lavfi na hora,
sem fixture binária. Rodar: python3 -m unittest test_applet_loudnorm -v
(ou direto: python3 test_applet_loudnorm.py)."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPLET = HERE / "applet_loudnorm.py"


def load_applet():
    spec = importlib.util.spec_from_file_location("applet_under_test", APPLET)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class AppletCase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.out = self.dir / "saida"
        self.env = {**os.environ, "MCPLIVE_APPLET_NO_NATIVE_SELECTOR": "1"}

    def tearDown(self):
        self.tmp.cleanup()

    def make_media(self, name, lavfi_args):
        path = self.dir / name
        proc = subprocess.run(["ffmpeg", "-hide_banner", "-v", "error", "-y",
                               *lavfi_args, str(path)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return path

    def run_applet(self, *args, stdin=None):
        proc = subprocess.run([sys.executable, str(APPLET), *args], input=stdin,
                              capture_output=True, text=True, env=self.env, timeout=300)
        try:
            report = json.loads(proc.stdout)
        except json.JSONDecodeError:
            self.fail(f"stdout não é JSON (rc={proc.returncode}):\n{proc.stdout}\n{proc.stderr}")
        return proc.returncode, report, proc.stderr

    def probe(self, path):
        proc = subprocess.run(["ffprobe", "-v", "error", "-show_format", "-show_streams",
                               "-of", "json", str(path)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        return json.loads(proc.stdout)

    def wizard_answers(self, input_path, confirm):
        module = load_applet()
        answers = [str(input_path), str(self.out)]
        answers += [""] * (len(module.PARAMS) - 2)  # Enter = padrão, um por vez
        answers.append(confirm)
        return "\n".join(answers) + "\n"

    def test_manifest_matches_params(self):
        module = load_applet()
        manifest = json.loads((HERE / "manifest.json").read_text())
        self.assertEqual(manifest["id"], module.APPLET_ID)
        self.assertEqual([p["id"] for p in manifest["parameters"]],
                         [p["name"] for p in module.PARAMS])
        self.assertTrue(manifest["capabilities"]["mcp_expose"])
        self.assertNotIn("models.use", manifest["permissions"])  # sem IA


import re


def measured_lufs(path):
    proc = subprocess.run(
        ["ffmpeg", "-hide_banner", "-i", str(path), "-vn",
         "-af", "loudnorm=I=-14:TP=-1:LRA=11:print_format=json", "-f", "null", "-"],
        capture_output=True, text=True)
    block = re.findall(r"\{[^{}]*\"input_i\"[^{}]*\}", proc.stderr, re.S)[-1]
    return json.loads(block)


class TestLoudnorm(AppletCase):
    def setUp(self):
        super().setUp()
        # Tom bem baixinho: loudness muito abaixo do alvo de -14 LUFS.
        self.audio = self.make_media("baixinho.wav", [
            "-f", "lavfi", "-i", "sine=frequency=440:duration=3",
            "-af", "volume=0.03", "-c:a", "pcm_s16le"])

    def base_args(self):
        return ["--input-file", str(self.audio), "--output-dir", str(self.out)]

    def test_plan_shows_measurement_and_writes_nothing(self):
        rc, report, _ = self.run_applet(*self.base_args())
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "awaiting_confirmation")
        self.assertLess(float(report["measured"]["input_i"]), -25)
        self.assertFalse(self.out.exists())

    def test_execute_reaches_target_loudness(self):
        rc, report, _ = self.run_applet(*self.base_args(), "--yes")
        self.assertEqual(rc, 0, report)
        output = Path(report["outputs"][0]["path"])
        self.assertTrue(output.is_file())
        after = measured_lufs(output)
        self.assertAlmostEqual(float(after["input_i"]), -14.0, delta=1.5)
        self.assertLessEqual(float(after["input_tp"]), -0.5)

    def test_keep_video_copies_image(self):
        video = self.make_media("com-video.mp4", [
            "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=2",
            "-f", "lavfi", "-i", "sine=frequency=440:duration=2",
            "-af", "volume=0.03", "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-c:a", "aac", "-shortest"])
        rc, report, _ = self.run_applet("--input-file", str(video),
                                        "--output-dir", str(self.out), "--yes")
        self.assertEqual(rc, 0, report)
        info = self.probe(report["outputs"][0]["path"])
        kinds = [s["codec_type"] for s in info["streams"]]
        self.assertIn("video", kinds)
        self.assertIn("audio", kinds)

    def test_wizard_refusal_aborts(self):
        rc, report, stderr = self.run_applet(
            "--interactive", stdin=self.wizard_answers(self.audio, "n"))
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "aborted")
        self.assertIn("Medido:", stderr)
        self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
