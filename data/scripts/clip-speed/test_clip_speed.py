# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet clip-speed (Fase 22) — sem editor, sem rede.

Roda com: python3 -m unittest test_clip_speed -v   (nesta pasta)
ou:       python3 script.py --self-test
"""

import importlib.util
import json
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).parent
_spec = importlib.util.spec_from_file_location("applet_clip_speed", HERE / "script.py")
applet = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = applet  # dataclass resolve o módulo por aqui
_spec.loader.exec_module(applet)


class TestManifestContract(unittest.TestCase):
    """Manifesto, wizard e script contam a mesma história."""

    @classmethod
    def setUpClass(cls):
        cls.manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))

    def test_id_and_entry(self):
        self.assertEqual(self.manifest["id"], "clip-speed")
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


class TestSpeed(unittest.TestCase):
    CLIPS = [{"clip_id": "clip:1", "duration_frames": 250,
              "start_frame": 0, "track_id": "track:1"},
             {"clip_id": "clip:2", "duration_frames": 250,
              "start_frame": 250, "track_id": "track:1"}]

    def test_modes(self):
        plan = applet.build_plan(self.CLIPS, applet.SpeedParams(factor=2.0, fps=25))
        self.assertEqual(plan["total_new_frames"], 250)
        fit = applet.build_plan(self.CLIPS, applet.SpeedParams(
            mode="fit-total", target_duration_s=10.0, fps=25))
        self.assertEqual(fit["total_new_frames"], 250)
        ops = plan["mcp_equivalent"]["arguments"]["operations"]
        self.assertTrue(all(o["op"] == "clip_edit" for o in ops))

    def test_collision_and_clamp_warnings(self):
        slow = applet.build_plan(self.CLIPS, applet.SpeedParams(factor=0.25, fps=25))
        self.assertTrue(any("colide" in w for w in slow["warnings"]))
        clamped = applet.build_plan(self.CLIPS, applet.SpeedParams(
            mode="target-duration", target_duration_s=0.1, fps=25))
        self.assertTrue(any("limitado" in w for w in clamped["warnings"]))

    def test_confirmation_gate(self):
        plan = applet.build_plan(self.CLIPS, applet.SpeedParams(fps=25))
        self.assertEqual(plan["confirm_token"], applet.build_plan(
            self.CLIPS, applet.SpeedParams(fps=25, dry_run=False))["confirm_token"])
        with self.assertRaises(applet.SpeedError):
            applet.confirm_plan(plan, None)
        self.assertTrue(applet.confirm_plan(plan, plan["confirm_token"])["confirmed"])


if __name__ == "__main__":
    unittest.main()
