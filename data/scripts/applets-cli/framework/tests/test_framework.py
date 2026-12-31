#!/usr/bin/env python3
"""Tests: python3 -m unittest discover -s tests -v  (needs ffmpeg)."""
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
EXAMPLE = ROOT / "examples" / "trim_clip.py"
FAKE_MCP = f"{sys.executable} {ROOT / 'tests' / 'fake_mcp_server.py'}"


def run(*argv, stdin="", env=None):
    return subprocess.run([sys.executable, str(EXAMPLE), *argv],
                          capture_output=True, text=True, input=stdin,
                          env={**os.environ, **(env or {})}, timeout=60)


class FrameworkTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.src = Path(cls.tmp.name) / "in.mp4"
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error",
                        "-f", "lavfi", "-i", "testsrc=duration=3:size=160x120:rate=10",
                        "-f", "lavfi", "-i", "sine=frequency=440:duration=3",
                        "-shortest", "-y", str(cls.src)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def out(self, name="out.mp4"):
        return str(Path(self.tmp.name) / name)

    def test_help_is_complete(self):
        p = run("--help")
        self.assertEqual(p.returncode, 0)
        for needle in ("usage: trim-clip", "--mode", "--json", "--pick-input",
                       "exit codes:", "examples:", "output contract:"):
            self.assertIn(needle, p.stdout)

    def test_ffmpeg_trim_json_envelope(self):
        p = run(str(self.src), self.out(), "--start", "0:01",
                "--duration", "1", "--overwrite", "--json")
        self.assertEqual(p.returncode, 0, p.stderr)
        env = json.loads(p.stdout)  # stdout is exactly one JSON object
        self.assertTrue(env["ok"])
        self.assertEqual(env["mode"], "ffmpeg")
        self.assertAlmostEqual(env["result"]["duration_seconds"], 1.0, delta=0.35)
        self.assertTrue(Path(self.out()).exists())

    def test_missing_input_exit_3_json(self):
        p = run("/nonexistent/nope.mp4", self.out("x.mp4"), "--json")
        self.assertEqual(p.returncode, 3)
        env = json.loads(p.stdout)
        self.assertFalse(env["ok"])
        self.assertEqual(env["error"]["code"], "input_not_found")
        self.assertIn("hint", env["error"])

    def test_usage_error_exit_2_json(self):
        p = run(str(self.src), self.out(), "--bogus-flag", "--json")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(json.loads(p.stdout)["error"]["code"], "usage_error")

    def test_output_exists_without_overwrite_exit_3(self):
        p = run(str(self.src), str(self.src), "--json")
        self.assertEqual(p.returncode, 3)
        self.assertEqual(json.loads(p.stdout)["error"]["code"], "output_exists")

    def test_confirmation_declined_exit_6(self):
        p = run(str(self.src), self.out("c.mp4"), "--duration", "1",
                "--confirm", stdin="n\n")
        self.assertEqual(p.returncode, 6, p.stdout + p.stderr)
        self.assertIn("Proceed?", p.stderr)
        self.assertFalse(Path(self.out("c.mp4")).exists())

    def test_confirmation_accepted(self):
        p = run(str(self.src), self.out("c2.mp4"), "--duration", "1",
                "--confirm", stdin="y\n")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertTrue(Path(self.out("c2.mp4")).exists())

    def test_dry_run_changes_nothing(self):
        target = self.out("dry.mp4")
        p = run(str(self.src), target, "--duration", "1", "--dry-run", "--json")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertTrue(json.loads(p.stdout)["result"]["dry_run"])
        self.assertFalse(Path(target).exists())

    def test_picker_unavailable_exit_4(self):
        p = run("--pick-input", self.out("p.mp4"), "--json",
                env={"MCPLIVE_PICKER": "none"})
        self.assertEqual(p.returncode, 4)
        self.assertEqual(json.loads(p.stdout)["error"]["code"],
                         "picker_unavailable")

    def test_mcp_mode_against_fake_server(self):
        p = run(str(self.src), self.out("m.mp4"), "--duration", "1",
                "--mode", "mcp", "--mcp-command", FAKE_MCP, "--json")
        self.assertEqual(p.returncode, 0, p.stderr)
        env = json.loads(p.stdout)
        self.assertEqual(env["mode"], "mcp")
        self.assertEqual(env["result"]["tool"], "trim_clip")
        self.assertEqual(env["result"]["echo"]["duration"], 1.0)

    def test_mcp_tool_error_exit_5(self):
        p = run(str(self.src), self.out("m2.mp4"), "--mode", "mcp",
                "--mcp-command", FAKE_MCP, "--mcp-tool", "fail", "--json")
        self.assertEqual(p.returncode, 5)
        self.assertEqual(json.loads(p.stdout)["error"]["code"], "mcp_tool_error")

    def test_mcp_missing_binary_exit_4_with_ffmpeg_hint(self):
        p = run(str(self.src), self.out("m3.mp4"), "--mode", "mcp",
                "--mcp-command", "/nonexistent/mcplive --mcp-stdio", "--json")
        self.assertEqual(p.returncode, 4)
        self.assertIn("ffmpeg", json.loads(p.stdout)["error"]["hint"])

    def test_auto_mode_prefers_mcp_when_command_set(self):
        p = run(str(self.src), self.out("a.mp4"), "--duration", "1", "--json",
                env={"MCPLIVE_MCP_COMMAND": FAKE_MCP})
        self.assertEqual(json.loads(p.stdout)["mode"], "mcp")


if __name__ == "__main__":
    unittest.main()
