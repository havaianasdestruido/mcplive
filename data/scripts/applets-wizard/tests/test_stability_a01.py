"""a01 stability: NaN/inf, respiro negativo, saida=entrada, export da cauda,
timeout MCP total (drip-feed) e linha nao-objeto. Comportamento observavel."""
import os
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), ".."))

from mcplive_applets.framework import Context, Param, Plan, ValidationError
from mcplive_applets.mcp_client import McpError, McpStdioClient
from mcplive_applets.silence import SilenceError, compute_cuts, execute, media_duration


class ParamFinite(unittest.TestCase):
    def test_nan_inf_rejected(self):
        p = Param("x", "X", "float", minimum=-90, maximum=0)
        for v in ("nan", "inf", "-inf", "1e999"):
            with self.assertRaises(ValidationError, msg=v):
                p.coerce(v)

    def test_int_inf_and_huge_rejected_cleanly(self):
        p = Param("x", "X", "int")
        for v in ("inf", "nan", "1e30"):
            with self.assertRaises(ValidationError, msg=v):
                p.coerce(v)

    def test_bool_garbage_rejected(self):
        p = Param("x", "X", "bool")
        with self.assertRaises(ValidationError):
            p.coerce("talvez")
        self.assertFalse(p.coerce("não"))
        self.assertTrue(p.coerce("sim"))


class CutsGuard(unittest.TestCase):
    def test_negative_respiro_rejected(self):
        with self.assertRaises(SilenceError):
            compute_cuts([(1, 2)], 3, "ms", -500)

    def test_percent_over_100_rejected(self):
        with self.assertRaises(SilenceError):
            compute_cuts([(1, 2)], 3, "percent", 150)


def make_wav(path, seconds=3):
    subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi",
                    "-i", f"sine=frequency=440:duration={seconds}",
                    "-c:a", "pcm_s16le", path], check=True)


class OutputGuardAndExport(unittest.TestCase):
    def test_plano_over_input_refused_and_input_intact(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "in.wav")
            make_wav(src)
            before = open(src, "rb").read()
            values = {"arquivo": src, "arquivo_saida": src, "acao": "plano"}
            plan = Plan(summary=[], data={"cortes": [], "total_removido_s": 0})
            with self.assertRaises(SilenceError):
                execute(values, plan, Context())
            self.assertEqual(open(src, "rb").read(), before)

    def test_export_single_head_keep_cuts_tail(self):
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "in.wav")
            out = os.path.join(td, "out.wav")
            make_wav(src, 3)
            values = {"arquivo": src, "arquivo_saida": out, "acao": "exportar"}
            plan = Plan(summary=[], data={
                "trechos_mantidos": [[0.0, 1.0]], "duracao_s": 3.0,
                "total_removido_s": 2.0, "cortes": [[1.0, 3.0]]})
            result = execute(values, plan, Context())
            self.assertAlmostEqual(result["duracao_nova_s"], 1.0, delta=0.15)
            self.assertAlmostEqual(media_duration(out), 1.0, delta=0.15)


DRIP_SERVER = textwrap.dedent("""
    import json, sys, time
    for line in sys.stdin:
        msg = json.loads(line)
        if msg.get("method") == "initialize":
            print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                              "result": {"protocolVersion": "2025-11-25"}}), flush=True)
        elif msg.get("method") == "tools/call":
            print("[1,2,3]", flush=True)
            for i in range(100):
                print(json.dumps({"jsonrpc": "2.0", "method": "notifications/progress",
                                  "params": {"i": i}}), flush=True)
                time.sleep(0.2)
""")


class McpTotalTimeout(unittest.TestCase):
    def test_drip_feed_hits_total_deadline(self):
        with tempfile.TemporaryDirectory() as td:
            srv = os.path.join(td, "drip.py")
            open(srv, "w").write(DRIP_SERVER)
            client = McpStdioClient(f"{sys.executable} {srv}", timeout=1.0)
            try:
                start = time.monotonic()
                with self.assertRaises(McpError):
                    client.call_tool("qualquer", {})
                self.assertLess(time.monotonic() - start, 5)
            finally:
                client.close()


if __name__ == "__main__":
    unittest.main()
