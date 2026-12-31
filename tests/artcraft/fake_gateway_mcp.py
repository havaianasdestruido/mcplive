#!/usr/bin/env python3
"""Fake ArtCraft MCP servers for the gateway tests (A22).

FAKE_KIND=gateway models `craft-ai-mcp --stdio`: argv must be exactly
["--stdio"] (anything else exits 2, like a strict CLI), and it serves
namespaced tools for more than one app. FAKE_KIND=direct models
`<app>-cli mcp`: argv must be exactly ["mcp"], one app's tools.
Every spawn/method/call is appended as a JSON line to $FAKE_LOG so tests
can prove which process ran, with which argv, or that none ran at all.
"""
import json, os, sys

KIND = os.environ.get("FAKE_KIND", "gateway")
LOG = os.environ.get("FAKE_LOG", "")
def _argv_ok(argv):
    if KIND == "gateway":
        return argv == ["--stdio"]
    # direct photocraft requires automation roots (A17)
    return argv == ["mcp"] or (len(argv) == 5 and argv[0] == "mcp"
        and argv[1] == "--automation-read-root" and argv[3] == "--automation-write-root")
TOOLS = ([{"name": "photocraft.adjust"}, {"name": "soundcraft.normalize"}]
         if KIND == "gateway" else [{"name": "adjust"}])


def log(entry):
    if LOG:
        with open(LOG, "a") as f:
            f.write(json.dumps(entry) + "\n")


log({"event": "spawn", "kind": KIND, "argv": sys.argv[1:]})
if not _argv_ok(sys.argv[1:]):
    print(f"fake-{KIND}: unknown option {sys.argv[1:]},",
          file=sys.stderr)
    sys.exit(2)

for line in sys.stdin:
    msg = json.loads(line)
    if "id" not in msg:
        continue
    method = msg.get("method")
    log({"event": "method", "kind": KIND, "method": method,
         "tool": (msg.get("params") or {}).get("name")})
    if method == "initialize":
        result = {"protocolVersion": "2025-06-18",
                  "serverInfo": {"name": f"fake-{KIND}"}}
    elif method == "tools/list":
        result = {"tools": TOOLS}
    elif method == "tools/call":
        name = msg["params"]["name"]
        if any(t["name"] == name for t in TOOLS):
            result = {"content": [{"type": "text",
                                   "text": f"{KIND}:{name}"}]}
        else:
            result = {"isError": True,
                      "content": [{"type": "text",
                                   "text": f"unknown tool {name}"}]}
    else:
        print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                          "error": {"code": -32601,
                                    "message": "unknown method"}}), flush=True)
        continue
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                      "result": result}), flush=True)
