#!/usr/bin/env python3
"""Phase 34 acceptance: launcher catalog -> detection -> MCP config -> live probe.

Uses faithful mocks when real apps are absent: a mock craft-launcher catalog
check (manifest rules), a mock craft-ai-mcp gateway and a mock mcplive binary
speaking real MCP JSON-RPC. The mocks also enforce their real argv
(mcplive --mcp, gateway --stdio) so a wrong-flags probe cannot pass.
Pass --mcplive <path> to probe the real binary; a missing explicit path
fails the detection step instead of silently probing another install.
"""
import argparse, json, pathlib, stat, sys, tempfile
sys.path.insert(0, str(pathlib.Path(__file__).parent))
import detect, mcp_config, validate_manifest

MOCK = '''#!/usr/bin/env python3
import json, sys
if "%(arg)s" not in sys.argv[1:]:
    print("expected %(arg)s, got " + repr(sys.argv[1:]), file=sys.stderr)
    sys.exit(2)
for line in sys.stdin:
    m = json.loads(line)
    if m.get("method") == "initialize":
        print(json.dumps({"jsonrpc":"2.0","id":m["id"],"result":{
            "protocolVersion":"2025-11-25","capabilities":{"tools":{}},
            "serverInfo":{"name":"%(name)s","version":"0.0.0-mock"}}}), flush=True)
    elif m.get("method") == "tools/list":
        print(json.dumps({"jsonrpc":"2.0","id":m["id"],"result":{"tools":[]}}), flush=True)
'''

def mock_binary(directory, name, expected_arg):
    p = pathlib.Path(directory) / name
    p.write_text(MOCK % {"name": name, "arg": expected_arg})
    p.chmod(p.stat().st_mode | stat.S_IEXEC)
    return str(p)

def run(real_mcplive=None):
    steps = []
    manifest = json.loads((pathlib.Path(__file__).parents[2] /
        "packaging/artcraft/mcplive.craft-app.json").read_text())
    steps.append(("catalog manifest valid", validate_manifest.validate(manifest) == []))
    with tempfile.TemporaryDirectory() as d:
        mcplive = real_mcplive or mock_binary(d, "mcplive", "--mcp")
        gateway = mock_binary(d, "craft-ai-mcp", "--stdio")
        det = detect.detect(mcplive)
        steps.append((f"detection + MCP probe ({'real' if real_mcplive else 'mock'})"
                      + ("" if det["detected"] else f": {det.get('error','')} Hint: {det.get('hint','')}"), det["detected"]))
        cfg = pathlib.Path(d) / "mcp.json"
        cfg.write_text(json.dumps({"mcpServers": {"Other": {"command": "x"}}}))
        mcp_config.merge_json(str(cfg), "json",
                              mcp_config.servers(mcplive, gateway, [d], False))
        # second merge must be a byte-stable no-op (idempotence)
        first = cfg.read_bytes()
        mcp_config.merge_json(str(cfg), "json",
                              mcp_config.servers(mcplive, gateway, [d], False))
        data = json.loads(cfg.read_text())["mcpServers"]
        steps.append(("config has ArtCraft+MCPLive, preserves others, merge idempotent",
                      {"ArtCraft", "MCPLive", "Other"} <= set(data) and cfg.read_bytes() == first))
        gw = detect.probe(gateway, args=("--stdio",))
        steps.append(("gateway probe (mock, --stdio)"
                      + ("" if gw["ok"] else f": {gw.get('error','')} Hint: {gw.get('hint','')}"), gw["ok"]))
    for name, ok in steps:
        print(("PASS " if ok else "FAIL ") + name)
    return all(ok for _, ok in steps)

if __name__ == "__main__":
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument("--mcplive", help="path to real mcplive binary")
    args = a.parse_args()
    sys.exit(0 if run(args.mcplive) else 1)
