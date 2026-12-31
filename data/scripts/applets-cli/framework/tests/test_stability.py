#!/usr/bin/env python3
"""Stability/fuzz regression tests (a03). Run with the rest of the suite:
python3 -m unittest discover -s tests -v   (needs ffmpeg)
"""
import contextlib
import io
import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "examples"))
EXAMPLE = ROOT / "examples" / "trim_clip.py"
FAKE_MCP = f"{sys.executable} {ROOT / 'tests' / 'fake_mcp_server.py'}"

from mcplive_applet import (AppletError, AppletSpec, Param, build_parser,  # noqa: E402
                            check_output_file, ffprobe_json, media_duration,
                            parse_integer, parse_number, parse_time,
                            require_binary, run_applet, run_ffmpeg)
from mcplive_applet.mcp_client import McpStdioClient  # noqa: E402
from trim_clip import SPEC  # noqa: E402


def strict_json(text):
    def reject(value):
        raise AssertionError(f"non-strict JSON constant {value}")
    return json.loads(text, parse_constant=reject)


def run_cli(*argv, stdin=b"", env=None, cwd=None, timeout=60):
    full_env = {**os.environ, "MCPLIVE_PICKER": "none"}
    full_env.pop("MCPLIVE_MCP_COMMAND", None)
    full_env.pop("MCPLIVE_APPLET_DEBUG", None)
    full_env.update(env or {})
    return subprocess.run([sys.executable, str(EXAMPLE), *argv],
                          capture_output=True, input=stdin, env=full_env,
                          cwd=cwd, timeout=timeout)


class StrictParsingTest(unittest.TestCase):
    def test_parse_time_rejects_non_finite_and_junk(self):
        for bad in ("nan", "inf", "-inf", "1:nan", "1:inf", "", ":", "1::2",
                    "1:2:3:4", "-5", "+5", " 5", "5 ", "1_0", "1e2", "0x10",
                    "9" * 400, "1:2:3.4.5", "abc"):
            with self.assertRaises(Exception, msg=bad):
                parse_time(bad)

    def test_parse_time_accepts_documented_forms(self):
        self.assertEqual(parse_time("90"), 90.0)
        self.assertEqual(parse_time("1:30"), 90.0)
        self.assertEqual(parse_time("00:01:30.5"), 90.5)
        self.assertEqual(parse_time(".5"), 0.5)
        self.assertEqual(parse_time("1:90"), 150.0)  # lenient, documented

    def test_parse_number_and_integer_strict(self):
        for bad in ("nan", "inf", "1e999", "1_0", " 1", "", "1,5"):
            with self.assertRaises(Exception, msg=bad):
                parse_number(bad)
        self.assertEqual(parse_number("-1.5e3"), -1500.0)
        for bad in ("1_0", "1.0", " 1", "", "9" * 5000):
            with self.assertRaises(Exception, msg=bad):
                parse_integer(bad)
        self.assertEqual(parse_integer("-42"), -42)


class SpecValidationTest(unittest.TestCase):
    def test_invalid_specs_raise_value_error_not_argparse_traceback(self):
        handler = lambda ctx, args: {}  # noqa: E731
        bad_specs = [
            lambda: AppletSpec("x", "d", [Param("json", "j")], handler),
            lambda: AppletSpec("x", "d", [Param("mode", "m")], handler),
            lambda: AppletSpec("x", "d", [Param("a", "a"), Param("a", "a")], handler),
            lambda: AppletSpec("x", "d", [Param("a", "a", type="boolean",
                                                positional=True)], handler),
            lambda: AppletSpec("x", "d", [], handler, supports_mcp=False,
                               supports_ffmpeg=False),
            lambda: AppletSpec("x", "d", [], handler, pickable_input="nope"),
            lambda: AppletSpec("x", "d", [Param("a-b", "a")], handler),
            lambda: AppletSpec("x", "d", [Param("a", "a", type="number",
                                                min=5, max=1)], handler),
            lambda: AppletSpec("x", "d", [Param("a", "a", type="number",
                                                default=float("nan"))], handler),
            lambda: AppletSpec("x", "d", [Param("a", "a", choices=[])], handler),
            lambda: AppletSpec("Bad Name", "d", [], handler),
            lambda: AppletSpec("x", "d", [Param("inp", "i", type="file-in",
                                                required=True)], handler,
                               pickable_input="inp"),
        ]
        for make in bad_specs:
            with self.assertRaises(ValueError):
                build_parser(make())


class CliContractTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.src = str(Path(cls.tmp.name) / "in.mp4")
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error",
                        "-f", "lavfi", "-i",
                        "testsrc=duration=2:size=160x120:rate=10",
                        "-y", cls.src], check=True)
        cls.out = str(Path(cls.tmp.name) / "out.mp4")

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_nan_and_inf_are_usage_errors_with_strict_json(self):
        for argv in (("--start", "nan"), ("--duration", "inf"),
                     ("--duration", "1_0"), ("--mcp-timeout", "nan"),
                     ("--mcp-timeout", "0"), ("--mcp-timeout", "-1")):
            p = run_cli(self.src, self.out, *argv, "--json")
            self.assertEqual(p.returncode, 2, argv)
            env = strict_json(p.stdout.decode())
            self.assertEqual(env["error"]["code"], "usage_error")
            self.assertEqual(env["version"], "1.0.0")
            self.assertIn(env["mode"], ("mcp", "ffmpeg"))

    def test_flag_abbreviations_not_accepted(self):
        p = run_cli(self.src, self.out, "--dry-run", "--jso")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(p.stdout, b"")  # --jso is not --json

    def test_json_equals_form_still_gets_json_usage_envelope(self):
        p = run_cli(self.src, self.out, "--bogus", "--json=true")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "usage_error")

    def test_json_after_double_dash_is_a_value_not_the_flag(self):
        p = run_cli(self.src, self.out, "--bogus", "--", "--json")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(p.stdout, b"")

    def test_usage_envelope_carries_real_version_and_mode(self):
        p = run_cli(self.src, self.out, "--mode", "mcp", "--bogus", "--json")
        env = strict_json(p.stdout.decode())
        self.assertEqual((env["version"], env["mode"]), ("1.0.0", "mcp"))

    def test_picker_error_envelope_carries_mode(self):
        p = run_cli("--pick-input", self.out, "--json")
        self.assertEqual(p.returncode, 4)
        self.assertEqual(strict_json(p.stdout.decode())["mode"], "ffmpeg")

    def test_pick_input_plus_explicit_input_is_conflict(self):
        p = run_cli(self.src, self.out, "--pick-input", "--dry-run", "--json")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "conflicting_parameters")

    def test_mcp_without_command_exit_4_not_internal(self):
        p = run_cli(self.src, self.out, "--mode", "mcp", "--json")
        self.assertEqual(p.returncode, 4)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "mcp_no_command")

    def test_mcp_unbalanced_quotes_exit_2(self):
        p = run_cli(self.src, self.out, "--mode", "mcp",
                    "--mcp-command", "'unclosed", "--json")
        self.assertEqual(p.returncode, 2)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "mcp_bad_command")

    def test_whitespace_mcp_env_means_auto_ffmpeg(self):
        p = run_cli(self.src, self.out, "--dry-run", "--json",
                    env={"MCPLIVE_MCP_COMMAND": "   "})
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(strict_json(p.stdout.decode())["mode"], "ffmpeg")

    def test_confirmation_matrix(self):
        cases = [(b"", 6), (b"n\n", 6), (b"garbage\n", 6), (b"\xff\xfe\n", 6),
                 (b"y\n", 0), (b"SIM\n", 0), (b"  yes  \n", 0)]
        for i, (stdin, expected) in enumerate(cases):
            out = str(Path(self.tmp.name) / f"confirm{i}.mp4")
            p = run_cli(self.src, out, "--duration", "0.5", "--confirm",
                        stdin=stdin)
            self.assertEqual(p.returncode, expected, (stdin, p.stderr))
            self.assertIn(b"Proceed?", p.stderr)

    def test_json_and_yes_skip_confirmation(self):
        for extra in (("--json",), ("--yes",)):
            out = str(Path(self.tmp.name) / "skip.mp4")
            p = run_cli(self.src, out, "--duration", "0.5", "--confirm",
                        "--dry-run", *extra, stdin=b"")
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertNotIn(b"Proceed?", p.stderr)

    def test_same_file_overwrite_refused_and_source_intact(self):
        before = Path(self.src).read_bytes()
        p = run_cli(self.src, self.src, "--overwrite", "--json")
        self.assertEqual(p.returncode, 3)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "output_same_as_input")
        self.assertEqual(Path(self.src).read_bytes(), before)

    def test_output_directory_and_parent_file_exit_3(self):
        p = run_cli(self.src, self.tmp.name, "--overwrite", "--json")
        self.assertEqual(p.returncode, 3)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "output_is_directory")
        p = run_cli(self.src, self.src + "/x.mp4", "--json")
        self.assertEqual(p.returncode, 3)
        self.assertEqual(strict_json(p.stdout.decode())["error"]["code"],
                         "output_dir_invalid")

    def test_broken_ffprobe_after_successful_trim_still_ok(self):
        out = str(Path(self.tmp.name) / "probe.mp4")
        p = run_cli(self.src, out, "--duration", "0.5", "--overwrite",
                    "--ffprobe", "/nonexistent/ffprobe", "--json")
        self.assertEqual(p.returncode, 0, p.stderr)
        env = strict_json(p.stdout.decode())
        self.assertIsNone(env["result"]["duration_seconds"])
        self.assertTrue(Path(out).exists())

    def test_dash_prefixed_output_filename(self):
        p = run_cli("--duration", "0.5", "--overwrite", "--json",
                    "--", self.src, "-dash.mp4", cwd=self.tmp.name)
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertTrue((Path(self.tmp.name) / "-dash.mp4").exists())

    def test_closed_stdout_json_exit_141_no_traceback(self):
        proc = subprocess.Popen(
            [sys.executable, str(EXAMPLE), "/nope.mp4", self.out, "--json"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        proc.stdout.close()
        err = proc.stderr.read()
        proc.stderr.close()
        proc.wait(timeout=60)
        self.assertEqual(proc.returncode, 141)
        self.assertNotIn(b"Traceback", err)


class InProcessContractTest(unittest.TestCase):
    def run_spec(self, spec, argv, stdin=""):
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(sys, "stdin", io.StringIO(stdin)), \
                contextlib.redirect_stdout(out), \
                contextlib.redirect_stderr(err):
            rc = run_applet(spec, argv)
        return rc, out.getvalue(), err.getvalue()

    def test_help_version_usage_return_codes_not_system_exit(self):
        rc, out, _ = self.run_spec(SPEC, ["--help"])
        self.assertEqual(rc, 0)
        self.assertIn("exit codes:", out)
        rc, out, _ = self.run_spec(SPEC, ["--version"])
        self.assertEqual((rc, out.strip()), (0, "trim-clip 1.0.0"))
        rc, out, _ = self.run_spec(SPEC, ["--bogus", "--json"])
        self.assertEqual(rc, 2)
        self.assertEqual(strict_json(out)["error"]["code"], "usage_error")

    def test_handler_non_finite_result_is_bad_result_not_invalid_json(self):
        spec = AppletSpec("x", "d", [], lambda c, a: {"x": float("nan")})
        rc, out, _ = self.run_spec(spec, ["--json"])
        self.assertEqual(rc, 1)
        env = strict_json(out)
        self.assertEqual(env["error"]["code"], "bad_result")

    def test_handler_result_sanitized_recursively(self):
        spec = AppletSpec("x", "d", [], lambda c, a: {
            "p": {"nested": Path("/tmp/a")}, "s": {2, 1}, (1, 2): b"ok"})
        rc, out, _ = self.run_spec(spec, ["--json"])
        self.assertEqual(rc, 0)
        result = strict_json(out)["result"]
        self.assertEqual(result["p"]["nested"], "/tmp/a")
        self.assertEqual(result["s"], [1, 2])
        self.assertEqual(result["(1, 2)"], "ok")

    def test_debug_env_zero_does_not_enable_traceback(self):
        def boom(ctx, args):
            raise RuntimeError("kaboom")
        spec = AppletSpec("x", "d", [], boom)
        with mock.patch.dict(os.environ, {"MCPLIVE_APPLET_DEBUG": "0"}):
            rc, out, _ = self.run_spec(spec, ["--json"])
        self.assertEqual(rc, 1)
        self.assertEqual(strict_json(out)["error"]["code"], "internal_error")
        with mock.patch.dict(os.environ, {"MCPLIVE_APPLET_DEBUG": "1"}):
            with self.assertRaises(RuntimeError):
                self.run_spec(spec, ["--json"])

    def test_handler_system_exit_becomes_error_envelope(self):
        spec = AppletSpec("x", "d", [], lambda c, a: sys.exit(3))
        rc, out, _ = self.run_spec(spec, ["--json"])
        self.assertEqual(rc, 1)
        self.assertEqual(strict_json(out)["error"]["code"], "internal_error")


MOCK_HDR = ("import json,sys\n"
            "def send(o):\n"
            " sys.stdout.write(o if isinstance(o,str) else json.dumps(o)+'\\n')\n"
            " sys.stdout.flush()\n")
MOCK_INIT = ("for line in sys.stdin:\n"
             " m=json.loads(line)\n"
             " if m.get('id') is None: continue\n"
             " if m['method']=='initialize':\n"
             "  send({'jsonrpc':'2.0','id':m['id'],"
             "'result':{'serverInfo':{'name':'x'}}}); continue\n")


class McpMockTest(unittest.TestCase):
    def client(self, body, timeout=3.0):
        tmp = tempfile.NamedTemporaryFile("w", suffix=".py", delete=False)
        tmp.write(body)
        tmp.close()
        self.addCleanup(os.unlink, tmp.name)
        return McpStdioClient(f"{sys.executable} {tmp.name}", timeout=timeout)

    def assert_mcp_error(self, body, code, exit_code, timeout=3.0,
                         max_seconds=10.0):
        client = self.client(body, timeout=timeout)
        started = time.monotonic()
        try:
            with self.assertRaises(AppletError) as caught:
                client.start()
                client.call_tool("x", {})
            self.assertEqual(caught.exception.code, code)
            self.assertEqual(int(caught.exception.exit_code), exit_code)
        finally:
            client.close()
        self.assertLess(time.monotonic() - started, max_seconds)

    def test_notification_flood_still_times_out_on_deadline(self):
        body = MOCK_HDR + ("import time\nfor line in sys.stdin:\n"
                           " m=json.loads(line)\n"
                           " if m.get('id') is None: continue\n"
                           " while True:\n"
                           "  send({'jsonrpc':'2.0',"
                           "'method':'notifications/progress','params':{}})\n"
                           "  time.sleep(0.02)\n")
        self.assert_mcp_error(body, "mcp_timeout", 7, timeout=0.5)

    def test_garbage_flood_still_times_out_on_deadline(self):
        body = MOCK_HDR + ("import time\nfor line in sys.stdin:\n"
                           " m=json.loads(line)\n"
                           " if m.get('id') is None: continue\n"
                           " while True:\n"
                           "  send('not json\\n'); time.sleep(0.02)\n")
        self.assert_mcp_error(body, "mcp_timeout", 7, timeout=0.5)

    def test_silent_server_timeout_and_close_are_bounded(self):
        self.assert_mcp_error("import time; time.sleep(30)\n",
                              "mcp_timeout", 7, timeout=0.5, max_seconds=10.0)

    def test_error_string_and_result_list_are_protocol_errors(self):
        self.assert_mcp_error(
            MOCK_HDR + MOCK_INIT +
            " send({'jsonrpc':'2.0','id':m['id'],'error':'oops'})\n",
            "mcp_rpc_error", 5)
        self.assert_mcp_error(
            MOCK_HDR + MOCK_INIT +
            " send({'jsonrpc':'2.0','id':m['id'],'result':[1,2]})\n",
            "mcp_protocol_error", 5)
        self.assert_mcp_error(
            MOCK_HDR + MOCK_INIT +
            " send({'jsonrpc':'2.0','id':m['id'],"
            "'result':{'content':'hello'}})\n",
            "mcp_protocol_error", 5)

    def test_noise_then_valid_and_string_id_and_invalid_utf8(self):
        body = (MOCK_HDR + "send('[1,2,3]\\n'); send('garbage\\n')\n" +
                "import sys; sys.stdout.buffer.write(b'\\xff\\xfe\\n');"
                "sys.stdout.buffer.flush()\n" + MOCK_INIT +
                " send({'jsonrpc':'2.0','id':str(m['id']),"
                "'result':{'structuredContent':{'ok':True},'content':[]}})\n")
        client = self.client(body, timeout=2)
        try:
            client.start()
            self.assertEqual(client.call_tool("x", {}), {"ok": True})
        finally:
            client.close()

    def test_structured_content_list_is_wrapped(self):
        body = (MOCK_HDR + MOCK_INIT +
                " send({'jsonrpc':'2.0','id':m['id'],"
                "'result':{'structuredContent':[1,2],'content':[]}})\n")
        client = self.client(body, timeout=2)
        try:
            client.start()
            self.assertEqual(client.call_tool("x", {}), {"value": [1, 2]})
        finally:
            client.close()

    def test_exit_immediately_reports_stderr_tail(self):
        client = self.client(
            "import sys; sys.stderr.write('bye reason\\n'); sys.exit(3)\n")
        try:
            with self.assertRaises(AppletError) as caught:
                client.start()
            self.assertEqual(caught.exception.code, "mcp_eof")
            self.assertIn("bye reason", caught.exception.message)
        finally:
            client.close()

    def test_invalid_timeouts_rejected_at_construction(self):
        for bad in (0, -1, float("nan"), float("inf"), "5", None, True):
            with self.assertRaises(AppletError) as caught:
                McpStdioClient("whatever", timeout=bad)
            self.assertEqual(caught.exception.code, "invalid_timeout")

    def test_none_and_unbalanced_commands(self):
        client = McpStdioClient(None)
        with self.assertRaises(AppletError) as caught:
            client.start()
        self.assertEqual(caught.exception.code, "mcp_no_command")
        with self.assertRaises(AppletError) as caught:
            McpStdioClient("'unclosed")
        self.assertEqual(caught.exception.code, "mcp_bad_command")


class FfmpegDirectTest(unittest.TestCase):
    def test_require_binary_empty_and_directory(self):
        for bad in ("", "   ", "/tmp"):
            with self.assertRaises(AppletError) as caught:
                require_binary(bad, "ffmpeg")
            self.assertEqual(int(caught.exception.exit_code), 4)

    def test_run_ffmpeg_validates_args_and_timeout(self):
        for args, kwargs in ((["-i", 3], {}), ("-i x", {}),
                             (["-version"], {"timeout": 0}),
                             (["-version"], {"timeout": float("inf")})):
            with self.assertRaises(AppletError):
                run_ffmpeg(args, **kwargs)

    def test_fake_ffprobe_garbage_is_backend_failed(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "ffprobe"
            fake.write_text("#!/bin/sh\necho 'not json'\n")
            fake.chmod(0o755)
            with self.assertRaises(AppletError) as caught:
                ffprobe_json("whatever.mp4", ffprobe=str(fake))
            self.assertEqual(int(caught.exception.exit_code), 5)

    def test_media_duration_rejects_nan(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "ffprobe"
            fake.write_text("#!/bin/sh\n"
                            "echo '{\"format\": {\"duration\": \"NaN\"}}'\n")
            fake.chmod(0o755)
            self.assertIsNone(media_duration("x.mp4", ffprobe=str(fake)))

    @unittest.skipUnless(hasattr(os, "mkfifo"), "needs mkfifo")
    def test_ffprobe_fifo_times_out_instead_of_hanging(self):
        with tempfile.TemporaryDirectory() as tmp:
            fifo = Path(tmp) / "pipe.mp4"
            os.mkfifo(fifo)
            started = time.monotonic()
            with self.assertRaises(AppletError) as caught:
                ffprobe_json(fifo, timeout=1)
            self.assertEqual(caught.exception.code, "ffprobe_timeout")
            self.assertLess(time.monotonic() - started, 10)

    def test_check_output_symlink_to_input(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "in.mp4"
            src.write_bytes(b"x")
            link = Path(tmp) / "link.mp4"
            link.symlink_to(src)
            with self.assertRaises(AppletError) as caught:
                check_output_file(link, overwrite=True, input_path=src)
            self.assertEqual(caught.exception.code, "output_same_as_input")
            dangling = Path(tmp) / "dangling.mp4"
            dangling.symlink_to(Path(tmp) / "missing.mp4")
            with self.assertRaises(AppletError) as caught:
                check_output_file(dangling, overwrite=False)
            self.assertEqual(caught.exception.code, "output_exists")


if __name__ == "__main__":
    unittest.main()
