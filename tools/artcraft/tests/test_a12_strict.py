"""Strict A12 tests: config validity, detection, executable docs, mocks."""
import copy
import json
import os
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent))
import a12_strict as a12  # noqa: E402

MANIFEST = {
    "$comment": "fixture", "binary": "mcplive",
    "bundle": "ultimate.quack.mcplive",
    "cli": {"bridge_args": ["--mcp-bridge"], "mcp_args": ["--mcp"],
            "name": "mcplive-cli"},
    "color": [0, 112, 192], "file_types": [".kdenlive", ".mlt"],
    "former_bundles": [], "former_ids": [], "former_names": [],
    "former_repo": None, "id": "mcplive", "ink_dark": [96, 176, 240],
    "ink_light": [0, 84, 148], "kind": "community",
    "mac_bundle_name": None, "mac_team": None, "msi_publisher": None,
    "name": "MCPLive", "platforms": ["linux", "windows", "macos"],
    "publisher": "havaianasdestruido", "repo": "havaianasdestruido/mcplive",
    "site": "https://github.com/havaianasdestruido/mcplive",
    "tagline": "Video editing for you and your AI agent",
}


class Manifest(unittest.TestCase):
    def test_valid(self):
        self.assertEqual(a12.validate_manifest_strict(MANIFEST), [])

    def test_mutations_rejected(self):
        cases = [
            {"color": [True, 0, 0]}, {"color": [0, 0, 256]},
            {"extra_key": 1}, {"platforms": ["linux", "linux"]},
            {"platforms": ["plan9"]}, {"file_types": ["kdenlive"]},
            {"repo": "storytold/mcplive"}, {"site": "http://x.example"},
            {"bundle": "nodots"}, {"binary": "/usr/bin/mcplive"},
            {"cli": {"name": "x", "mcp_args": ["mcp"], "bridge_args": ["--b"]}},
            {"former_ids": [""]}, {"mac_team": 42}, {"id": "MCPLive"},
        ]
        for mut in cases:
            m = copy.deepcopy(MANIFEST)
            m.update(mut)
            self.assertTrue(a12.validate_manifest_strict(m), mut)
        m = copy.deepcopy(MANIFEST)
        del m["tagline"]
        self.assertTrue(a12.validate_manifest_strict(m))
        self.assertTrue(a12.validate_manifest_strict(["not", "a", "dict"]))


class Config(unittest.TestCase):
    def test_all_formats_roundtrip_strict(self):
        with tempfile.TemporaryDirectory() as d:
            srv = a12.build_servers("/opt/mcplive", "/opt/craft-ai-mcp",
                                    roots=[d], bridge=True)
            for fmt in ("json", "vscode", "codex"):
                parsed = a12.parse_config(fmt, a12.render_config(fmt, srv))
                a12.validate_servers(parsed, bridge=True)
                self.assertEqual(parsed["MCPLive"]["args"], ["--mcp-bridge"])
                self.assertEqual(parsed["ArtCraft"]["args"], ["--stdio"])

    def test_roots_use_pathsep_and_must_be_absolute_unique(self):
        srv = a12.build_servers(roots=["/a", "/b"])
        self.assertEqual(srv["MCPLive"]["env"]["MCPLIVE_MCP_ROOTS"],
                         os.pathsep.join(["/a", "/b"]))
        for bad in (["relative"], ["/a", "/a"], ["/a" + os.pathsep + "/b"]):
            with self.assertRaises(a12.StrictError):
                a12.build_servers(roots=bad)

    def test_command_injection_rejected(self):
        for bad in ("", "  ", "mcplive\nrm -rf /", "mcplive\x00"):
            with self.assertRaises(a12.StrictError):
                a12.build_servers(mcplive=bad)

    def test_merge_preserves_and_is_idempotent(self):
        srv = a12.build_servers()
        existing = json.dumps({"mcpServers": {"Other": {"command": "x"}},
                               "unrelated": {"keep": True}})
        once = a12.merge_config_text("json", existing, srv)
        data = json.loads(once)
        self.assertEqual(data["mcpServers"]["Other"], {"command": "x"})
        self.assertEqual(data["unrelated"], {"keep": True})
        self.assertEqual(a12.merge_config_text("json", once, srv), once)
        vs = json.loads(a12.merge_config_text("vscode", "{}", srv))
        self.assertEqual(vs["servers"]["MCPLive"]["type"], "stdio")

    def test_merge_rejects_malformed_existing(self):
        srv = a12.build_servers()
        for bad in ("{oops", "[1,2]", '{"mcpServers": []}'):
            with self.assertRaises(a12.StrictError):
                a12.merge_config_text("json", bad, srv)
        with self.assertRaises(a12.StrictError):
            a12.merge_config_text("codex", "", srv)

    def test_validate_servers_rejects_drift(self):
        srv = a12.build_servers()
        srv["ArtCraft"]["args"] = ["--mcp"]  # gateway probed/launched wrong
        with self.assertRaises(a12.StrictError):
            a12.validate_servers(srv)

    def test_atomic_write(self):
        with tempfile.TemporaryDirectory() as d:
            p = pathlib.Path(d) / "mcp.json"
            a12.write_config_atomic(p, "{}\n")
            self.assertEqual(p.read_text(), "{}\n")
            self.assertEqual([x.name for x in pathlib.Path(d).iterdir()],
                             ["mcp.json"])


class Detection(unittest.TestCase):
    def test_explicit_missing_fails_closed_no_fallback(self):
        with tempfile.TemporaryDirectory() as d:
            good = a12.make_mock(d, "mcplive", ["--mcp"])
            with self.assertRaises(a12.StrictError):
                a12.find_binary(explicit=str(pathlib.Path(d) / "nope"),
                                env={"PATH": d})
            self.assertEqual(a12.find_binary(env={"MCPLIVE_BIN": good}), good)
            self.assertEqual(a12.find_binary(env={"PATH": d}), good)
            self.assertIsNone(a12.find_binary(env={"PATH": ""}))

    def test_directory_is_not_a_binary(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(a12.StrictError):
                a12.find_binary(explicit=d, env={})

    def test_desktop_entry_exec_parsing(self):
        text = ("[Desktop Entry]\nName=MCPLive\n"
                "Exec=\"/opt/my apps/mcplive\" --flag %U\n"
                "[Desktop Action x]\nExec=/bin/other\n")
        self.assertEqual(a12.parse_desktop_exec(text), "/opt/my apps/mcplive")
        self.assertIsNone(a12.parse_desktop_exec("[Desktop Entry]\nName=X\n"))


class ProbeAndAcceptance(unittest.TestCase):
    def test_mock_acceptance_all_pass(self):
        steps = a12.run_acceptance(MANIFEST)
        self.assertTrue(all(ok for _, ok, _ in steps), steps)
        self.assertGreaterEqual(len(steps), 5)

    def test_wrong_argv_mock_fails_probe(self):
        with tempfile.TemporaryDirectory() as d:
            gw = a12.make_mock(d, "craft-ai-mcp", ["--stdio"])
            self.assertTrue(a12.probe_argv([gw, "--stdio"])["ok"])
            self.assertFalse(a12.probe_argv([gw, "--mcp"])["ok"])

    def test_probe_rejects_garbage_and_missing_tools(self):
        def garbage(argv, payload, timeout):
            return 0, "hello\n", ""
        self.assertFalse(a12.probe_argv(["x"], runner=garbage)["ok"])

        def no_tools(argv, payload, timeout):
            init = {"jsonrpc": "2.0", "id": 1, "result": {
                "protocolVersion": "2025-11-25",
                "serverInfo": {"name": "x", "version": "1"}}}
            return 0, json.dumps(init) + "\n", ""
        self.assertFalse(a12.probe_argv(["x"], runner=no_tools)["ok"])


class DocsExecutable(unittest.TestCase):
    DOC = ("# T\n\n```sh\n"
           "python3 tools/artcraft/a12_strict.py acceptance\n"
           "python3 tools/artcraft/mcp_config.py --format codex --bridge\n"
           "```\n")

    def test_good_doc(self):
        self.assertEqual(a12.check_doc_commands(self.DOC), [])

    def test_bad_docs_rejected(self):
        for doc in ("```sh\nrm -rf /\n```\n",
                    "```sh\npython3 tools/artcraft/x.py --nope\n```\n",
                    "```sh\npython3 elsewhere.py\n```\n",
                    "```sh\npython3 tools/artcraft/x.py\n"):
            self.assertTrue(a12.check_doc_commands(doc), doc)
        self.assertTrue(a12.check_doc_commands(
            self.DOC, tool_exists=lambda p: False))


if __name__ == "__main__":
    unittest.main(verbosity=2)
