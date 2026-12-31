# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes sintéticos do applet burn-in-subtitles (Fase 22) — sem editor, sem rede.

Roda com: python3 -m unittest test_burn_in_subtitles -v   (nesta pasta)
ou:       python3 script.py --self-test
"""

import importlib.util
import json
import subprocess
import sys
import unittest
from pathlib import Path

HERE = Path(__file__).parent
_spec = importlib.util.spec_from_file_location("applet_burn_in_subtitles", HERE / "script.py")
applet = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = applet  # dataclass resolve o módulo por aqui
_spec.loader.exec_module(applet)


class TestManifestContract(unittest.TestCase):
    """Manifesto, wizard e script contam a mesma história."""

    @classmethod
    def setUpClass(cls):
        cls.manifest = json.loads((HERE / "manifest.json").read_text(encoding="utf-8"))

    def test_id_and_entry(self):
        self.assertEqual(self.manifest["id"], "burn-in-subtitles")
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


class TestBurnIn(unittest.TestCase):
    def test_srt_parse_and_style(self):
        cues = applet.parse_srt_cues(
            "1\n00:00:01,000 --> 00:00:02,000\nOi\n")
        self.assertEqual(len(cues), 1)
        self.assertEqual(applet.hex_to_ass_color("#FFFFFF"), "&H00FFFFFF")
        style = applet.force_style(applet.BurnInParams(position="bottom"))
        self.assertIn("Alignment=2", style)

    def test_plan_and_confirmation_gate(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            video = Path(tmp) / "v.mp4"; video.write_bytes(b"\x00" * 32)
            subs = Path(tmp) / "v.srt"
            subs.write_text("1\n00:00:00,000 --> 00:00:01,000\nOi\n",
                            encoding="utf-8")
            plan = applet.build_plan(video, subs, applet.BurnInParams())
            apply_plan_dry = applet.build_plan(
                video, subs, applet.BurnInParams(dry_run=False))
            self.assertEqual(plan["confirm_token"],
                             apply_plan_dry["confirm_token"])
            self.assertFalse(plan["applied"])
            self.assertTrue(plan["output"].endswith("v-legendado.mp4"))
            with self.assertRaises(applet.BurnInError):
                applet.apply_plan(plan, None)
            with self.assertRaises(applet.BurnInError):
                applet.apply_plan(plan, "token-de-outro-plano")

    def test_bad_params_rejected(self):
        for params in (applet.BurnInParams(font_size=2),
                       applet.BurnInParams(primary_color="azul"),
                       applet.BurnInParams(position="diagonal")):
            with self.assertRaises(applet.BurnInError):
                params.validate()


if __name__ == "__main__":
    unittest.main()
