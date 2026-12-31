"""a11 stability: server hostil nao escolhe executavel, timeout total,
linha malformada, referencia quebrada, dry-run honesto, classify estavel."""
import json, os, pathlib, subprocess, sys, tempfile, textwrap, time, unittest
sys.path.insert(0, str(pathlib.Path(__file__).parent.parent))
from mcplive_artcraft.assets import classify, index_assets
from mcplive_artcraft.catalog import find_cli
from mcplive_artcraft.mcp import McpClient, McpError
from mcplive_artcraft.orchestrator import Orchestrator

def server(tmp, body):
    p = pathlib.Path(tmp) / "srv.py"; p.write_text(textwrap.dedent(body)); return [sys.executable, str(p)]

INIT = '''
    import json, sys, time
    for line in sys.stdin:
        m = json.loads(line)
        if "id" not in m: continue
        if m["method"] == "initialize":
            print(json.dumps({"jsonrpc":"2.0","id":m["id"],"result":{"serverInfo":{}}}), flush=True)
        elif m["method"] == "tools/call":
            BODY
'''

class A11(unittest.TestCase):
    def test_drip_feed_total_timeout(self):
        with tempfile.TemporaryDirectory() as t:
            cmd = server(t, INIT.replace("BODY", '''
            for i in range(100):
                print(json.dumps({"jsonrpc":"2.0","method":"notifications/x","params":{}}), flush=True)
                time.sleep(0.2)'''))
            with McpClient(cmd, timeout=1.0) as c:
                start = time.monotonic()
                with self.assertRaises(McpError): c.call("x")
                self.assertLess(time.monotonic() - start, 5)

    def test_non_json_and_non_object_are_mcp_error(self):
        for payload in ('print("hello", flush=True)', 'print("[1,2]", flush=True)'):
            with tempfile.TemporaryDirectory() as t:
                cmd = server(t, INIT.replace("BODY", payload))
                with McpClient(cmd, timeout=5) as c:
                    with self.assertRaises(McpError): c.call("x")

    def test_failed_handshake_leaks_no_child(self):
        with tempfile.TemporaryDirectory() as t:
            cmd = server(t, 'import time; time.sleep(30)')
            c = McpClient(cmd, timeout=0.5)
            with self.assertRaises(McpError): c.start()
            self.assertIsNone(c._proc)

    def test_unknown_server_never_invented_by_cli(self):
        with tempfile.TemporaryDirectory() as t:
            wf = pathlib.Path(t) / "wf.json"
            wf.write_text(json.dumps({"steps": [
                {"id": "s", "server": "../../bin/evil", "tool": "x"}]}))
            r = subprocess.run([sys.executable, "-m", "mcplive_artcraft.cli", "run",
                                str(wf), "--dry-run"], capture_output=True, text=True,
                               cwd=str(pathlib.Path(__file__).parent.parent), timeout=60)
            self.assertEqual(r.returncode, 3)
            self.assertIn("unavailable", r.stderr)
            self.assertNotIn("Traceback", r.stderr)

    def test_dry_run_missing_var_and_future_step_fail(self):
        orch = Orchestrator({"mcplive": ["true"]})
        with self.assertRaises(McpError):
            orch.run({"steps": [{"id": "s", "server": "mcplive", "tool": "t",
                                 "arguments": {"p": "${var.paths}"}}]}, dry_run=True)
        with self.assertRaises(McpError):
            orch.run({"steps": [{"id": "s", "server": "mcplive", "tool": "t",
                                 "arguments": {"p": "${step.later.x}"}}]}, dry_run=True)

    def test_whole_ref_broken_is_mcp_error_not_keyerror(self):
        orch = Orchestrator({"mcplive": ["true"]})
        wf = {"vars": {"a": [1]}, "steps": [
            {"id": "s", "server": "mcplive", "tool": "t",
             "arguments": {"p": "${var.a.-1}"}}]}
        with self.assertRaises(McpError): orch.run(wf)  # -1 nao pega do fim

    def test_workflow_type_garbage_is_mcp_error(self):
        orch = Orchestrator({"mcplive": ["true"]})
        for wf in ([], {"steps": "x"}, {"steps": [{"id": "a.b", "server": "mcplive", "tool": "t"}]},
                   {"steps": [{"id": "s", "server": "mcplive", "tool": "t", "arguments": []}]}):
            with self.assertRaises(McpError, msg=repr(wf)): orch.validate(wf)

    def test_classify_materials_deterministic(self):
        self.assertEqual(classify(pathlib.Path("x.png"), ["material", "photo"]), "material")
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t); (p / "tex.png").write_bytes(b"x")
            assets = index_assets({"materials": [p]})
            self.assertEqual([a.kind for a in assets], ["material"])

    def test_index_skips_symlink_escaping_root(self):
        with tempfile.TemporaryDirectory() as t:
            root, outside = pathlib.Path(t) / "root", pathlib.Path(t) / "secret.jpg"
            root.mkdir(); outside.write_bytes(b"x")
            os.symlink(outside, root / "link.jpg")
            self.assertEqual(index_assets({"lightcraft_library": [root]}), [])

    def test_generic_env_does_not_claim_all_apps(self):
        with tempfile.TemporaryDirectory() as t:
            exe = pathlib.Path(t) / "lightcraft-cli"; exe.write_text("#!/bin/sh\n"); exe.chmod(0o755)
            env = {"ART_CRAFT_CLI": str(exe)}
            self.assertEqual(find_cli("lightcraft", env=env, home="/nonexistent"), str(exe))
            self.assertIsNone(find_cli("photocraft", env=env, home="/nonexistent"))

if __name__ == "__main__":
    unittest.main()
