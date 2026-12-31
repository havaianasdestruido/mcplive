# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet applet-thumbnail: mídia gerada com lavfi na hora,
sem fixture binária. Rodar: python3 -m unittest test_applet_thumbnail -v
(ou direto: python3 test_applet_thumbnail.py)."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPLET = HERE / "applet_thumbnail.py"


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


class TestThumbnail(AppletCase):
    def setUp(self):
        super().setUp()
        self.video = self.make_media("clipe.mp4", [
            "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=25:duration=4",
            "-c:v", "libx264", "-pix_fmt", "yuv420p"])

    def base_args(self, *extra):
        return ["--input-file", str(self.video), "--output-dir", str(self.out), *extra]

    def test_awaiting_confirmation_writes_nothing(self):
        rc, report, _ = self.run_applet(*self.base_args())
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "awaiting_confirmation")
        self.assertFalse(self.out.exists())

    def test_single_thumbnail_width(self):
        rc, report, _ = self.run_applet(
            *self.base_args("--time-seconds", "2", "--width", "320"), "--yes")
        self.assertEqual(rc, 0, report)
        info = self.probe(report["outputs"][0]["path"])
        self.assertEqual(info["streams"][0]["width"], 320)
        self.assertEqual(info["streams"][0]["height"], 180)

    def test_count_spaced_thumbnails(self):
        rc, report, _ = self.run_applet(
            *self.base_args("--count", "3", "--width", "160", "--format", "png"), "--yes")
        self.assertEqual(rc, 0, report)
        self.assertEqual(len(report["outputs"]), 3)
        for output in report["outputs"]:
            self.assertTrue(Path(output["path"]).is_file())
            self.assertEqual(self.probe(output["path"])["streams"][0]["width"], 160)

    def test_representative_frame(self):
        rc, report, _ = self.run_applet(
            *self.base_args("--time-seconds", "2", "--representative",
                            "--window-seconds", "2", "--width", "160"), "--yes")
        self.assertEqual(rc, 0, report)
        self.assertTrue(Path(report["outputs"][0]["path"]).is_file())

    def test_time_beyond_duration_is_usage_error(self):
        rc, report, _ = self.run_applet(*self.base_args("--time-seconds", "99"), "--yes")
        self.assertEqual(rc, 2)
        self.assertIn("duração", report["message"])

    def test_wizard_refusal_aborts(self):
        rc, report, stderr = self.run_applet(
            "--interactive", stdin=self.wizard_answers(self.video, "n"))
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "aborted")
        self.assertIn("Resumo", stderr)
        self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
