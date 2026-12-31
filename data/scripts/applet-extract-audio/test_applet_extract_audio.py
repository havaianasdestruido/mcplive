# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet applet-extract-audio: mídia gerada com lavfi na hora,
sem fixture binária. Rodar: python3 -m unittest test_applet_extract_audio -v
(ou direto: python3 test_applet_extract_audio.py)."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPLET = HERE / "applet_extract_audio.py"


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


class TestExtractAudio(AppletCase):
    def setUp(self):
        super().setUp()
        self.video = self.make_media("clipe.mp4", [
            "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=3",
            "-f", "lavfi", "-i", "sine=frequency=880:duration=3",
            "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"])

    def base_args(self, *extra):
        return ["--input-file", str(self.video), "--output-dir", str(self.out), *extra]

    def test_awaiting_confirmation_writes_nothing(self):
        rc, report, _ = self.run_applet(*self.base_args())
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "awaiting_confirmation")
        self.assertFalse(self.out.exists())

    def test_execute_mp3_audio_only(self):
        rc, report, _ = self.run_applet(*self.base_args("--format", "mp3"), "--yes")
        self.assertEqual(rc, 0, report)
        info = self.probe(report["outputs"][0]["path"])
        self.assertEqual([s["codec_type"] for s in info["streams"]], ["audio"])
        self.assertEqual(info["streams"][0]["codec_name"], "mp3")
        self.assertAlmostEqual(float(info["format"]["duration"]), 3.0, delta=0.3)

    def test_trim_and_wav(self):
        rc, report, _ = self.run_applet(
            *self.base_args("--format", "wav", "--start-seconds", "1",
                            "--duration-seconds", "1"), "--yes")
        self.assertEqual(rc, 0, report)
        info = self.probe(report["outputs"][0]["path"])
        self.assertAlmostEqual(float(info["format"]["duration"]), 1.0, delta=0.2)

    def test_video_without_audio_is_usage_error(self):
        silent = self.make_media("mudo.mp4", [
            "-f", "lavfi", "-i", "color=red:size=160x120:rate=10:duration=1",
            "-c:v", "libx264", "-pix_fmt", "yuv420p"])
        rc, report, _ = self.run_applet("--input-file", str(silent),
                                        "--output-dir", str(self.out), "--yes")
        self.assertEqual(rc, 2)
        self.assertIn("áudio", report["message"])

    def test_wizard_confirm(self):
        rc, report, _ = self.run_applet(
            "--interactive", stdin=self.wizard_answers(self.video, "s"))
        self.assertEqual(rc, 0, report)
        self.assertTrue(Path(report["outputs"][0]["path"]).is_file())


if __name__ == "__main__":
    unittest.main()
