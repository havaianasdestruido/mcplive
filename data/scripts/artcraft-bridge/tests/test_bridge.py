import json, pathlib, sys, tempfile, textwrap, unittest
sys.path.insert(0, str(pathlib.Path(__file__).parent.parent))
from mcplive_artcraft.assets import bin_manifest, index_assets, search
from mcplive_artcraft.catalog import APPS, discover, find_cli
from mcplive_artcraft.mcp import McpClient
from mcplive_artcraft.orchestrator import Orchestrator

FAKE = textwrap.dedent("""
    import json, sys
    for line in sys.stdin:
        m = json.loads(line)
        if "id" not in m: continue
        if m["method"] == "initialize": r = {"serverInfo": {"name": "fake"}}
        elif m["method"] == "tools/list": r = {"tools": [{"name": "echo"}]}
        elif m["method"] == "tools/call": r = {"echoed": m["params"]["arguments"]}
        else: r = {}
        print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": r}), flush=True)
""")

class Bridge(unittest.TestCase):
    def test_catalog(self):
        self.assertIn("lightcraft", APPS)
        self.assertEqual(len(discover(env={}, home="/nonexistent")), len(APPS))
    def test_find_cli_env(self):
        with tempfile.TemporaryDirectory() as t:
            exe = pathlib.Path(t) / "lightcraft-cli"; exe.write_text("#!/bin/sh\n"); exe.chmod(0o755)
            self.assertEqual(find_cli("lightcraft", env={"LIGHTCRAFT_CLI": str(exe)}), str(exe))
    def test_assets_and_manifest(self):
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            (p / "sunset.jpg").write_bytes(b"x"); (p / "warm.cube").write_text("t")
            (p / "note.txt").write_text("t")
            a = index_assets({"lightcraft_library": [p], "luts": [p]})
            self.assertEqual({x.kind for x in a}, {"photo", "lut"})
            self.assertEqual(len(bin_manifest(a)["items"]), 1)
            self.assertEqual(len(search(a, "warm", "lut")), 1)
    def test_mcp_and_orchestrator(self):
        with tempfile.TemporaryDirectory() as t:
            fake = pathlib.Path(t) / "fake.py"; fake.write_text(FAKE)
            cmd = [sys.executable, str(fake)]
            with McpClient(cmd) as c:
                self.assertEqual(c.tools()[0]["name"], "echo")
                self.assertEqual(c.call("echo", {"a": 1})["echoed"], {"a": 1})
            orch = Orchestrator({"mcplive": cmd, "lightcraft": cmd})
            out = orch.run({"vars": {"x": "hi"}, "steps": [
                {"id": "one", "server": "lightcraft", "tool": "echo", "arguments": {"v": "${var.x}"}},
                {"id": "two", "server": "mcplive", "tool": "echo",
                 "arguments": {"v": "${step.one.echoed.v}"}}]})
            self.assertEqual(out["results"]["two"]["echoed"]["v"], "hi")
            self.assertTrue(orch.run({"steps": [
                {"id": "s", "server": "mcplive", "tool": "echo"}]}, dry_run=True)["dry_run"])
    def test_validate_rejects_unknown_server(self):
        with self.assertRaises(Exception):
            Orchestrator({}).validate({"steps": [{"id": "s", "server": "nope", "tool": "t"}]})

if __name__ == "__main__":
    unittest.main()
