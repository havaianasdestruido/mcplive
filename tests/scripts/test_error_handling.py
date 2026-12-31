# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Error/traceback behaviour: a broken user script must never take the
host down (Phase 18: "erro com traceback legível sem derrubar o editor").

Each case writes a small hostile/broken script to a temp dir and runs it
through support.run_script, which models the host boundary. The host must
always get a structured result: ok=False, the exception type, a readable
message and the full traceback text to show the user.
"""

import tempfile
import textwrap
import unittest
from pathlib import Path

from support import run_script


class ErrorHandlingBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="mcplive-errors-")
        cls.dir = Path(cls.tmp.name)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def write_script(self, name, source):
        path = self.dir / name
        path.write_text(textwrap.dedent(source), encoding="utf-8")
        return path


class TestTracebackSurfacing(ErrorHandlingBase):
    def test_runtime_exception_surfaces_type_message_and_traceback(self):
        script = self.write_script("boom.py", """
            def explode():
                raise RuntimeError("kaboom in user script")
            explode()
        """)
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "RuntimeError")
        self.assertIn("kaboom in user script", result.error_message)
        self.assertIn("Traceback (most recent call last):",
                      result.traceback_text)
        self.assertIn("boom.py", result.traceback_text)
        self.assertIn("explode", result.traceback_text)

    def test_syntax_error_is_reported_not_raised(self):
        script = self.write_script("syntax.py", "def broken(:\n    pass\n")
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "SyntaxError")
        self.assertIn("syntax.py", result.stderr)

    def test_missing_entrypoint_file(self):
        result = run_script(self.dir / "ghost.py")
        self.assertFalse(result.ok)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(result.error_type)

    def test_nonzero_exit_without_traceback(self):
        script = self.write_script("exit3.py", """
            import sys
            print("giving up", file=sys.stderr)
            sys.exit(3)
        """)
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.returncode, 3)
        self.assertEqual(result.error_type, "ScriptExit")
        self.assertIn("giving up", result.error_message)
        self.assertEqual(result.traceback_text, "")

    def test_exit_zero_without_json_result_is_an_error(self):
        script = self.write_script("silent.py", "print('hello, no json here')\n")
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "InvalidOutput")

    def test_garbage_stdout_with_valid_output_file_is_ok(self):
        # Scripts may log to stdout; the JSON result file is authoritative.
        script = self.write_script("chatty.py", """
            import argparse, json
            p = argparse.ArgumentParser()
            p.add_argument("--input"); p.add_argument("--output")
            p.add_argument("--params", default="{}")
            a = p.parse_args()
            print("debug noise, definitely not json")
            with open(a.output, "w") as fh:
                json.dump({"done": True}, fh)
        """)
        result = run_script(script)
        self.assertTrue(result.ok, result.stderr)
        self.assertEqual(result.output, {"done": True})

    def test_json_on_stdout_accepted_when_no_output_file(self):
        script = self.write_script("stdout_json.py", """
            import json
            print(json.dumps({"via": "stdout"}))
        """)
        result = run_script(script)
        self.assertTrue(result.ok, result.stderr)
        self.assertEqual(result.output, {"via": "stdout"})

    def test_hanging_script_times_out_and_host_survives(self):
        script = self.write_script("hang.py", """
            import time
            while True:
                time.sleep(60)
        """)
        result = run_script(script, timeout=2)
        self.assertFalse(result.ok)
        self.assertTrue(result.timed_out)
        self.assertEqual(result.error_type, "Timeout")
        self.assertIsNone(result.returncode)

    def test_keyboard_interrupt_style_exit(self):
        script = self.write_script("interrupt.py", "raise KeyboardInterrupt\n")
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "KeyboardInterrupt")

    def test_huge_stderr_does_not_break_reporting(self):
        script = self.write_script("loud.py", """
            import sys
            sys.stderr.write("x" * 200000 + "\\n")
            raise ValueError("after the noise")
        """)
        result = run_script(script)
        self.assertFalse(result.ok)
        self.assertEqual(result.error_type, "ValueError")
        self.assertIn("after the noise", result.error_message)

    def test_host_can_run_next_script_after_a_crash(self):
        bad = self.write_script("crash.py", "raise SystemExit(1)\n")
        good = self.write_script("fine.py", """
            import argparse, json
            p = argparse.ArgumentParser()
            p.add_argument("--input"); p.add_argument("--output")
            p.add_argument("--params", default="{}")
            a = p.parse_args()
            with open(a.output, "w") as fh:
                json.dump({"ok": True}, fh)
        """)
        self.assertFalse(run_script(bad).ok)
        self.assertTrue(run_script(good).ok)


if __name__ == "__main__":
    unittest.main()
