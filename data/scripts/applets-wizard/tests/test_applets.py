"""Testes do framework + applet cortar-silêncio (áudio sintético via ffmpeg).

Rodar:  python3 -m unittest discover -s tests -v
GUI (precisa display/Xvfb):  xvfb-run python3 -m unittest discover -s tests -v
"""
import json
import os
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from mcplive_applets import registry
from mcplive_applets.filepicker import choose_backend, pick_file
from mcplive_applets.framework import Context, ValidationError, WizardSession
from mcplive_applets.mcp_client import McpError, McpStdioClient
from mcplive_applets.silence import (
    compute_cuts, make_applet, media_duration, parse_silencedetect)

FAKE_SERVER = f"{sys.executable} {os.path.join(os.path.dirname(__file__), 'fake_mcp_server.py')}"


def make_synthetic_wav(path):
    """tom 1s + silêncio 2s + tom 1s + silêncio 1,5s + tom 1s = 6,5s."""
    subprocess.run(
        ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
         "-f", "lavfi", "-i", "sine=frequency=440:duration=1",
         "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono:d=2",
         "-f", "lavfi", "-i", "sine=frequency=660:duration=1",
         "-f", "lavfi", "-i", "anullsrc=r=44100:cl=mono:d=1.5",
         "-f", "lavfi", "-i", "sine=frequency=880:duration=1",
         "-filter_complex",
         "[0][1][2][3][4]concat=n=5:v=0:a=1[a]", "-map", "[a]", path],
        check=True)


class FrameworkTest(unittest.TestCase):
    def test_wizard_one_by_one_then_confirmation(self):
        applet = make_applet()
        with tempfile.TemporaryDirectory() as tmp:
            wav = os.path.join(tmp, "a.wav")
            make_synthetic_wav(wav)
            s = WizardSession(applet)
            self.assertEqual(s.current().name, "arquivo")
            s.set_current(wav)
            self.assertEqual(s.current().name, "preset")
            s.set_current("agressivo")  # preset preenche os seguintes
            self.assertEqual(s.values["limiar_db"], -30.0)
            self.assertEqual(s.values["respiro"], 50.0)
            self.assertTrue(s.back())
            self.assertEqual(s.current().name, "preset")
            s.set_current("padrao")
            for _ in range(s.total - s.index):
                s.set_current(s.values[s.current().name])
            self.assertTrue(s.at_confirmation)
            lines = "\n".join(s.confirmation_lines())
            self.assertIn("corte(s)", lines)
            self.assertIn("Limiar de silêncio: -40 dB", lines)
            result = s.confirm(Context())
            self.assertTrue(os.path.isfile(result["plano_json"]))

    def test_validation_teaches_and_stays(self):
        s = WizardSession(make_applet())
        with self.assertRaises(ValidationError):
            s.set_current("/nao/existe.wav")
        self.assertEqual(s.current().name, "arquivo")
        with tempfile.TemporaryDirectory() as tmp:
            wav = os.path.join(tmp, "a.wav")
            make_synthetic_wav(wav)
            s.set_current(wav)
            s.set_current("padrao")
            with self.assertRaises(ValidationError):  # limiar fora da faixa
                s.set_current(5)
            self.assertEqual(s.current().name, "limiar_db")

    def test_confirm_before_confirmation_refused(self):
        s = WizardSession(make_applet())
        with self.assertRaises(ValidationError):
            s.confirm(Context())


class FilePickerTest(unittest.TestCase):
    def test_backend_per_platform(self):
        which = lambda tool: f"/usr/bin/{tool}"
        self.assertEqual(choose_backend("win32", {}, which), "tkinter")
        self.assertEqual(choose_backend("darwin", {}, which), "tkinter")
        self.assertEqual(
            choose_backend("linux", {"XDG_CURRENT_DESKTOP": "KDE"}, which),
            "kdialog")
        self.assertEqual(
            choose_backend("linux", {"XDG_CURRENT_DESKTOP": "GNOME"}, which),
            "zenity")
        self.assertEqual(choose_backend("linux", {}, lambda t: None), "tkinter")

    def test_zenity_pick_and_cancel(self):
        class Proc:
            def __init__(self, out):
                self.stdout = out
        got = pick_file(backend="zenity",
                        runner=lambda cmd, **kw: Proc("/tmp/x.wav\n"))
        self.assertEqual(got, "/tmp/x.wav")
        cancelled = pick_file(backend="zenity",
                              runner=lambda cmd, **kw: Proc(""))
        self.assertIsNone(cancelled)


class McpClientTest(unittest.TestCase):
    def test_initialize_list_and_call(self):
        with McpStdioClient(FAKE_SERVER, timeout=10) as client:
            self.assertEqual(client.server_info["serverInfo"]["name"], "fake-mcplive")
            self.assertEqual(client.list_tools()[0]["name"], "edit_workflow")
            result = client.call_tool("edit_workflow",
                                      {"action": "remove_silences"})
            self.assertTrue(result["applied"])

    def test_is_error_becomes_exception(self):
        with McpStdioClient(FAKE_SERVER, timeout=10) as client:
            with self.assertRaises(McpError) as cm:
                client.call_tool("edit_workflow", {"action": "explode"})
            self.assertIn("boom", str(cm.exception))

    def test_no_command_teaches(self):
        with self.assertRaises(McpError) as cm:
            McpStdioClient("")
        self.assertIn("MCPLIVE_MCP_CMD", str(cm.exception))


class SilenceTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.wav = os.path.join(cls.tmp.name, "sintetico.wav")
        make_synthetic_wav(cls.wav)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def values(self, **over):
        v = make_applet().defaults()
        v.update(arquivo=self.wav, arquivo_saida="")
        v.update(over)
        return v

    def test_parse_silencedetect_eof(self):
        stderr = ("[silencedetect] silence_start: 1.0\n"
                  "[silencedetect] silence_end: 3.0 | silence_duration: 2.0\n"
                  "[silencedetect] silence_start: 5.5\n")
        self.assertEqual(parse_silencedetect(stderr, 6.5),
                         [(1.0, 3.0), (5.5, 6.5)])

    def test_compute_cuts_ms_and_percent(self):
        silences = [(1.0, 3.0), (4.0, 5.5)]
        cuts, keep = compute_cuts(silences, 6.5, "ms", 100)
        self.assertEqual(cuts, [(1.1, 2.9), (4.1, 5.4)])
        self.assertEqual(keep, [(0.0, 1.1), (2.9, 4.1), (5.4, 6.5)])
        # 10% do silêncio mantido: 2s -> 0,1s de cada lado; 1,5s -> 0,075s
        cuts, _ = compute_cuts(silences, 6.5, "percent", 10)
        self.assertAlmostEqual(cuts[0][0], 1.1)
        self.assertAlmostEqual(cuts[1][0], 4.075)
        # respiro maior que o silêncio: corte some
        cuts, _ = compute_cuts([(1.0, 1.2)], 2.0, "ms", 500)
        self.assertEqual(cuts, [])

    def test_plan_on_synthetic_audio(self):
        applet = make_applet()
        plan = applet.build_plan(self.values())
        self.assertEqual(len(plan.data["cortes"]), 2)
        self.assertAlmostEqual(plan.data["total_removido_s"], 3.02, delta=0.15)
        ranges = plan.data["mcp_equivalent"]["arguments"]["silence_ranges"]
        self.assertEqual(len(ranges), 2)
        self.assertTrue(all(isinstance(f, int) for r in ranges for f in r))

    def test_export_shrinks_audio(self):
        applet = make_applet()
        out = os.path.join(self.tmp.name, "cortado.wav")
        values = self.values(acao="exportar", arquivo_saida=out)
        result = applet.execute(values, applet.build_plan(values), Context())
        self.assertAlmostEqual(media_duration(out), 6.5 - 3.02, delta=0.2)
        self.assertEqual(result["arquivo_exportado"], out)

    def test_mcp_action_via_fake_server(self):
        applet = make_applet()
        values = self.values(acao="mcp")
        with McpStdioClient(FAKE_SERVER, timeout=10) as client:
            result = applet.execute(values, applet.build_plan(values),
                                    Context(mcp_client=client))
        echo = result["mcp_result"]["echo"]
        self.assertEqual(echo["name"], "edit_workflow")
        self.assertEqual(echo["arguments"]["action"], "remove_silences")
        self.assertEqual(echo["arguments"]["padding_frames"], 0)

    def test_percent_over_100_teaches(self):
        applet = make_applet()
        with self.assertRaises(Exception) as cm:
            applet.build_plan(self.values(respiro_modo="percent", respiro=150))
        self.assertIn("até 100", str(cm.exception))


class CliTest(unittest.TestCase):
    def test_cli_end_to_end_plan(self):
        with tempfile.TemporaryDirectory() as tmp:
            wav = os.path.join(tmp, "a.wav")
            make_synthetic_wav(wav)
            proc = subprocess.run(
                [sys.executable, "-m", "mcplive_applets", "run", "cortar-silencio",
                 "--cli", "--yes", "--set", f"arquivo={wav}",
                 "--set", "preset=agressivo"],
                input="\n" * 12, capture_output=True, text=True,
                cwd=os.path.join(os.path.dirname(__file__), ".."), timeout=60)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("Confirmação final", proc.stdout)
            plan_path = os.path.join(tmp, "a.plano-silencio.json")
            with open(plan_path, encoding="utf-8") as fh:
                plan = json.load(fh)
            self.assertEqual(plan["parametros"]["limiar_db"], -30.0)
            self.assertEqual(len(plan["cortes"]), 2)


@unittest.skipUnless(os.environ.get("DISPLAY"), "GUI precisa de display (xvfb-run)")
class GuiTest(unittest.TestCase):
    def test_gui_steps_to_confirmation_and_back(self):
        from mcplive_applets.gui import WizardWindow
        with tempfile.TemporaryDirectory() as tmp:
            wav = os.path.join(tmp, "a.wav")
            make_synthetic_wav(wav)
            window = WizardWindow(make_applet(), ctx=Context())
            try:
                window.root.update()
                self.assertIn("Arquivo", window.heading.cget("text"))
                self.assertIn("1 de", window.step_label.cget("text"))
                window.var.set(wav)
                window._primary()          # -> preset (radio)
                window.var.set("padrao")
                window._primary()          # -> limiar
                self.assertIn("Limiar", window.heading.cget("text"))
                window._back()
                self.assertIn("Preset", window.heading.cget("text"))
                window._primary()
                while not window.session.at_confirmation:
                    param = window.session.current()
                    window.var.set(str(window.session.values[param.name] or ""))
                    window._primary()
                window.root.update()
                self.assertIn("Confirmar", window.heading.cget("text"))
                window._primary()          # confirma: grava plano JSON
                self.assertIsNotNone(window.result)
                self.assertTrue(os.path.isfile(window.result["plano_json"]))
            finally:
                window.root.destroy()


if __name__ == "__main__":
    unittest.main()
