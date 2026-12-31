# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet reframe-aspect (Fase 22) — sem editor, sem rede.

Roda com: python3 -m unittest test_reframe_aspect -v   (nesta pasta)
ou:       python3 script.py --self-test
"""

import importlib.util
import json
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).parent
_spec = importlib.util.spec_from_file_location("applet_reframe_aspect", HERE / "script.py")
applet = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = applet  # dataclass resolve o módulo por aqui
_spec.loader.exec_module(applet)


class TestManifestContract(unittest.TestCase):
    """Manifesto, wizard e script contam a mesma história."""

    @classmethod
    def setUpClass(cls):
        cls.manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))

    def test_id_and_entry(self):
        self.assertEqual(self.manifest["id"], "reframe-aspect")
        self.assertEqual(self.manifest["entry"], "script.py")
        self.assertFalse(self.manifest["ai"])

    def test_wizard_selector_params_confirmation(self):
        steps = self.manifest["wizard"]["steps"]
        self.assertEqual(steps[0]["kind"], "native-selector")
        self.assertEqual(steps[-1]["kind"], "confirmation")
        self.assertTrue(self.manifest["wizard"]["one_parameter_at_a_time"])
        self.assertTrue(self.manifest["wizard"]["confirmation"]["required"])
        # Um parâmetro por passo, na mesma ordem dos parâmetros do manifesto.
        step_params = [s["parameter"] for s in steps[1:-1]]
        self.assertEqual(step_params,
                         [p["name"] for p in self.manifest["parameters"]])
        self.assertEqual(len(step_params), len(set(step_params)))

    def test_wizard_matches_script(self):
        manifest_steps = [(s["step"], s["kind"], s["parameter"])
                          for s in self.manifest["wizard"]["steps"]]
        script_steps = [(s["step"], s["kind"], s["parameter"])
                        for s in applet.WIZARD_STEPS]
        self.assertEqual(manifest_steps, script_steps)

    def test_every_parameter_documented_pt_en(self):
        for p in self.manifest["parameters"]:
            self.assertGreaterEqual(len(p["description"]["pt-BR"]), 40, p["name"])
            self.assertGreaterEqual(len(p["description"]["en"]), 40, p["name"])
            self.assertIn("default", p)
            if p["type"] == "enum":
                self.assertIn(p["default"], p["choices"])


class TestSelfTestAndCli(unittest.TestCase):
    def test_self_test(self):
        result = applet.self_test()
        self.assertEqual(result["self_test"], "ok")
        self.assertTrue(all(c["ok"] for c in result["checks"]))

    def test_cli_wizard_and_self_test(self):
        for flag in ("--wizard", "--self-test"):
            proc = subprocess.run(
                [sys.executable, str(HERE / "script.py"), flag],
                capture_output=True, text=True)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            json.loads(proc.stdout)


class TestReframe(unittest.TestCase):
    def test_output_sizes_even(self):
        for aspect, height in (("16:9", 1080), ("9:16", 1920), ("1:1", 1080)):
            w, h = applet.output_size(
                applet.ReframeParams(target_aspect=aspect, output_height=height))
            self.assertEqual(w % 2, 0)
            self.assertEqual(h % 2, 0)

    def test_crop_focus_and_modes(self):
        clips = [{"clip_id": "clip:1", "width": 1920, "height": 1080}]
        for mode in applet.MODES:
            plan = applet.build_plan(clips, applet.ReframeParams(mode=mode))
            self.assertEqual(plan["items"][0]["output_size"],
                             {"width": 1080, "height": 1920})
            self.assertIn("scale", plan["items"][0]["ffmpeg_filter"])
        left = applet.build_plan(clips, applet.ReframeParams(focus_x=0.0))
        self.assertEqual(left["items"][0]["crop_rect"]["x"], 0)

    def test_confirmation_gate(self):
        clips = [{"clip_id": "clip:1", "width": 1280, "height": 720}]
        plan = applet.build_plan(clips, applet.ReframeParams())
        self.assertEqual(plan["confirm_token"], applet.build_plan(
            clips, applet.ReframeParams(dry_run=False))["confirm_token"])
        with self.assertRaises(applet.ReframeError):
            applet.confirm_plan(plan, "errado")
        self.assertTrue(applet.confirm_plan(plan, plan["confirm_token"])["confirmed"])


if __name__ == "__main__":
    unittest.main()
