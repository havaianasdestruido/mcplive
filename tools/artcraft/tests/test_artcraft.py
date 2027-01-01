import json, pathlib, sys, tempfile
sys.path.insert(0, str(pathlib.Path(__file__).parent.parent))
import mcp_config, validate_manifest

def test_manifest_valid():
    m = json.loads((pathlib.Path(__file__).parents[3] / "packaging/artcraft/mcplive.craft-app.json").read_text())
    assert validate_manifest.validate(m) == []

def test_manifest_rejects_storytold_community():
    assert validate_manifest.validate({"id": "x", "name": "X", "kind": "community", "repo": "storytold/x", "bundle": "b", "color": [0,0,0], "ink_light": [0,0,0], "ink_dark": [0,0,0], "tagline": "t", "publisher": "p", "binary": "x"})

def test_all_formats_have_both_servers():
    srv = mcp_config.servers("mcplive", "craft-ai-mcp", ["/videos"], False)
    j = json.loads(mcp_config.render("json", srv))
    assert j["mcpServers"]["ArtCraft"]["args"] == ["--stdio"]
    assert j["mcpServers"]["MCPLive"]["env"]["MCPLIVE_MCP_ROOTS"] == "/videos"
    v = json.loads(mcp_config.render("vscode", srv))
    assert v["servers"]["MCPLive"]["type"] == "stdio"
    t = mcp_config.render("codex", srv)
    assert "[mcp_servers.ArtCraft]" in t and "[mcp_servers.MCPLive]" in t

def test_merge_preserves_other_servers():
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "mcp.json"
        p.write_text(json.dumps({"mcpServers": {"Other": {"command": "x"}}}))
        mcp_config.merge_json(str(p), "json", mcp_config.servers("mcplive", None, [], True))
        data = json.loads(p.read_text())
        assert data["mcpServers"]["Other"]["command"] == "x"
        assert data["mcpServers"]["MCPLive"]["args"] == ["--mcp-bridge"]

# --- a12 stability regressions: hostile config / paths / idempotence ---
import os, pytest
import detect

def test_merge_refuses_hostile_config_untouched():
    with tempfile.TemporaryDirectory() as d:
        for content in ("[]", "null", '{"mcpServers": []}', '{"mcpServers": null}',
                        '{\n // jsonc\n "mcpServers": {}}'):
            p = pathlib.Path(d) / "mcp.json"
            p.write_text(content)
            with pytest.raises(ValueError):
                mcp_config.merge_json(str(p), "json", mcp_config.servers("mcplive", None, [], False))
            assert p.read_text() == content

def test_merge_idempotent_and_converges_without_gateway():
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "mcp.json"
        p.write_text("{}")
        srv = mcp_config.servers("mcplive", "craft-ai-mcp", ["/v", "/v", ""], False)
        mcp_config.merge_json(str(p), "json", srv)
        first = p.read_bytes()
        mcp_config.merge_json(str(p), "json", srv)
        assert p.read_bytes() == first
        mcp_config.merge_json(str(p), "json", mcp_config.servers("mcplive", None, [], False))
        data = json.loads(p.read_text())["mcpServers"]
        assert "ArtCraft" not in data and "env" not in data["MCPLive"]

def test_roots_use_pathsep_and_empty_command_rejected():
    env = mcp_config.servers("mcplive", None, ["/a", "/b"], False)["MCPLive"]["env"]
    assert env["MCPLIVE_MCP_ROOTS"] == os.pathsep.join(["/a", "/b"])
    with pytest.raises(ValueError):
        mcp_config.servers("", None, [], False)

def test_manifest_rejects_traversal_and_type_tricks():
    base = {"id": "x", "name": "X", "kind": "community", "repo": "me/x", "bundle": "b.x",
            "color": [0, 0, 0], "ink_light": [0, 0, 0], "ink_dark": [0, 0, 0],
            "tagline": "t", "publisher": "p", "binary": "x"}
    for mut in ({"binary": "../../bin/sh"}, {"binary": "/bin/sh"},
                {"bundle": "../../etc/x"}, {"repo": "Storytold/x"},
                {"color": [True, 0, 0]}, {"platforms": ["plan9"]}, {"name": 3}):
        assert validate_manifest.validate({**base, **mut}), mut
    assert validate_manifest.validate("nope")

def test_probe_survives_non_dict_stdout():
    with tempfile.TemporaryDirectory() as d:
        p = pathlib.Path(d) / "fake"
        p.write_text("#!/usr/bin/env python3\nprint('[]')\nprint('\"hi\"')\n")
        p.chmod(0o755)
        assert detect.probe(str(p), timeout=5)["ok"] is False

def test_detect_explicit_missing_fails_closed(monkeypatch):
    monkeypatch.setenv("MCPLIVE_BIN", "/bin/true")
    assert detect.find_binary("/no/such/mcplive") is None

def test_cursor_and_vscode_portable_declare_stdio():
    # Cursor (.cursor/mcp.json) and VS Code Copilot (.mcp.json) entries
    # declare type stdio under mcpServers; plain json (Claude) does not.
    srv = mcp_config.servers("mcplive", None, ["/videos"], False)
    for fmt in ("cursor", "vscode-portable"):
        d = json.loads(mcp_config.render(fmt, srv))
        assert d["mcpServers"]["MCPLive"]["type"] == "stdio", fmt
        assert d["mcpServers"]["MCPLive"]["args"] == ["--mcp"]
    assert "type" not in json.loads(mcp_config.render("json", srv))["mcpServers"]["MCPLive"]

def test_codex_startup_timeout_for_qt_cold_start():
    # Codex handshakes with a 30s default; a Qt cold start can exceed it.
    import tomllib
    srv = mcp_config.servers("mcplive", "craft-ai-mcp", [], False)
    d = tomllib.loads(mcp_config.render("codex", srv))
    assert d["mcp_servers"]["MCPLive"]["startup_timeout_sec"] == 120
    assert "startup_timeout_sec" not in d["mcp_servers"]["ArtCraft"]
