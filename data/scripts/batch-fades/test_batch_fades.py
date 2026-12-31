# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet batch-fades (Fase 22) — sem editor, sem rede.

Roda com: python3 -m unittest test_batch_fades -v   (nesta pasta)
ou:       python3 script.py --self-test
"""

import importlib.util
import json
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).parent
_spec = importlib.util.spec_from_file_location("applet_batch_fades", HERE / "script.py")
applet = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = applet  # dataclass resolve o módulo por aqui
_spec.loader.exec_module(applet)


class TestManifestContract(unittest.TestCase):
    """Manifesto, wizard e script contam a mesma história."""

    @classmethod
    def setUpClass(cls):
        cls.manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))

    def test_id_and_entry(self):
        self.assertEqual(self.manifest["id"], "batch-fades")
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


class TestFades(unittest.TestCase):
    CLIPS = [{"clip_id": "clip:1", "duration_frames": 250, "start_frame": 0},
             {"clip_id": "clip:2", "duration_frames": 10, "start_frame": 250},
             {"clip_id": "clip:3", "duration_frames": 250, "start_frame": 260}]

    def test_skip_and_calls(self):
        plan = applet.build_plan(self.CLIPS, applet.FadesParams(fps=25))
        self.assertEqual(plan["confirm_token"], applet.build_plan(
            self.CLIPS, applet.FadesParams(fps=25, dry_run=False))["confirm_token"])
        self.assertEqual([s["clip_id"] for s in plan["skipped"]], ["clip:2"])
        tools = {c["tool"] for c in plan["mcp_equivalent"]["calls"]}
        self.assertEqual(tools, {"audio_edit", "effect_edit"})

    def test_only_edges(self):
        plan = applet.build_plan(self.CLIPS, applet.FadesParams(
            only_edges=True, skip_shorter_than_s=0, fps=25))
        by_id = {i["clip_id"]: i for i in plan["items"]}
        self.assertGreater(by_id["clip:1"]["fade_in_frames"], 0)
        self.assertEqual(by_id["clip:1"]["fade_out_frames"], 0)
        self.assertEqual(by_id["clip:3"]["fade_in_frames"], 0)
        self.assertGreater(by_id["clip:3"]["fade_out_frames"], 0)

    def test_confirmation_gate(self):
        plan = applet.build_plan(self.CLIPS, applet.FadesParams(fps=25))
        self.assertEqual(plan["confirm_token"], applet.build_plan(
            self.CLIPS, applet.FadesParams(fps=25, dry_run=False))["confirm_token"])
        with self.assertRaises(applet.FadesError):
            applet.confirm_plan(plan, "errado")
        self.assertTrue(applet.confirm_plan(plan, plan["confirm_token"])["confirmed"])


if __name__ == "__main__":
    unittest.main()
