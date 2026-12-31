# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet applet-scene-cut: mídia gerada com lavfi na hora,
sem fixture binária. Rodar: python3 -m unittest test_applet_scene_cut -v
(ou direto: python3 test_applet_scene_cut.py)."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPLET = HERE / "applet_scene_cut.py"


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


class TestSceneCut(AppletCase):
    def setUp(self):
        super().setUp()
        # 3 cenas de cor sólida (preto/branco/vermelho; score de cena 1.0), 1s cada, com áudio.
        self.video = self.make_media("tres-cenas.mp4", [
            "-f", "lavfi", "-i", "color=black:size=320x240:rate=25:duration=1",
            "-f", "lavfi", "-i", "color=white:size=320x240:rate=25:duration=1",
            "-f", "lavfi", "-i", "color=red:size=320x240:rate=25:duration=1",
            "-f", "lavfi", "-i", "sine=frequency=440:duration=3",
            "-filter_complex", "[0][1][2]concat=n=3:v=1:a=0[v]",
            "-map", "[v]", "-map", "3:a", "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-c:a", "aac", "-shortest"])

    def base_args(self):
        return ["--input-file", str(self.video), "--output-dir", str(self.out)]

    def test_awaiting_confirmation_writes_nothing(self):
        rc, report, _ = self.run_applet(*self.base_args())
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "awaiting_confirmation")
        self.assertEqual(len(report["scenes"]), 3)
        self.assertFalse(self.out.exists())

    def test_dry_run_plan(self):
        rc, report, _ = self.run_applet(*self.base_args(), "--dry-run")
        self.assertEqual(rc, 0)
        self.assertEqual(report["status"], "dry_run")
        starts = [s["start"] for s in report["scenes"]]
        self.assertEqual(starts[0], 0.0)
        self.assertAlmostEqual(starts[1], 1.0, delta=0.15)
        self.assertAlmostEqual(starts[2], 2.0, delta=0.15)

    def test_execute_cuts_three_scenes(self):
        rc, report, _ = self.run_applet(*self.base_args(), "--yes")
        self.assertEqual(rc, 0, report)
        self.assertEqual(report["status"], "ok")
        self.assertEqual(len(report["outputs"]), 3)
        for output in report["outputs"]:
            info = self.probe(output["path"])
            self.assertAlmostEqual(float(info["format"]["duration"]), 1.0, delta=0.25)
        # segunda vez sem overwrite: recusa (saída 2), sem tocar nos arquivos
        rc, report, _ = self.run_applet(*self.base_args(), "--yes")
        self.assertEqual(rc, 2)
        self.assertEqual(report["status"], "error")

    def test_wizard_one_by_one_and_final_confirmation(self):
        rc, report, stderr = self.run_applet(
            "--interactive", stdin=self.wizard_answers(self.video, "n"))
        self.assertEqual(rc, 3)
        self.assertEqual(report["status"], "aborted")
        self.assertIn("Resumo", stderr)
        self.assertFalse(self.out.exists())
        rc, report, _ = self.run_applet(
            "--interactive", stdin=self.wizard_answers(self.video, "s"))
        self.assertEqual(rc, 0, report)
        self.assertEqual(len(report["outputs"]), 3)


if __name__ == "__main__":
    unittest.main()
