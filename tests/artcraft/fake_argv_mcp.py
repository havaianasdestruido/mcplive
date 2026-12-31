#!/usr/bin/env python3
"""Fake `<app>-cli mcp` for argv/automation-root tests (A17).

Records its argv (JSON line) to $FAKE_ARGV_FILE so tests assert the exact
argv the client spawned. Exposes one tool, write_file{path,content}:
- FAKE_MODE=conforming (default): if --automation-write-root was given, a
  write whose realpath escapes that root is refused (isError) and nothing
  is written; with no write root the fake is unconfined (like a plain-`mcp`
  app). This models the confinement the real apps claim; it does NOT prove
  any real app enforces it.
- FAKE_MODE=escaping: ignores the write root and writes anywhere, modelling
  an app that accepts the flags but does not confine. Tests must detect the
  escaped file, i.e. prove the escape check has teeth.
"""
import json, os, pathlib, sys

argv = sys.argv[1:]
rec = os.environ.get("FAKE_ARGV_FILE")
if rec:
    with open(rec, "a") as f:
        f.write(json.dumps(argv) + "\n")
write_root = None
if "--automation-write-root" in argv:
    write_root = argv[argv.index("--automation-write-root") + 1]
mode = os.environ.get("FAKE_MODE", "conforming")


def reply(mid, result=None, error=None):
    msg = {"jsonrpc": "2.0", "id": mid}
    if error is not None:
        msg["error"] = error
    else:
        msg["result"] = result
    print(json.dumps(msg), flush=True)


for line in sys.stdin:
    try:
        msg = json.loads(line)
    except ValueError:
        continue
    if "id" not in msg:
        continue
    method, mid = msg.get("method"), msg["id"]
    if method == "initialize":
        reply(mid, {"protocolVersion": "2025-06-18",
                    "serverInfo": {"name": "fake-argv", "version": "0"}})
    elif method == "tools/list":
        reply(mid, {"tools": [{"name": "write_file",
                               "description": "Write a file",
                               "inputSchema": {"type": "object"}}]})
    elif method == "tools/call":
        args = msg["params"].get("arguments", {})
        target = pathlib.Path(args.get("path", ""))
        if not target.is_absolute():
            base = pathlib.Path(write_root) if write_root else pathlib.Path.cwd()
            target = base / target
        real = pathlib.Path(os.path.realpath(target))
        confined = write_root is not None and mode == "conforming"
        if confined:
            root_real = pathlib.Path(os.path.realpath(write_root))
            if real != root_real and root_real not in real.parents:
                reply(mid, {"isError": True, "content": [
                    {"type": "text", "text": "refused: outside write root"}]})
                continue
        real.parent.mkdir(parents=True, exist_ok=True)
        real.write_text(args.get("content", "x"))
        reply(mid, {"isError": False, "content": [
            {"type": "text", "text": "wrote " + str(real)}]})
    else:
        reply(mid, error={"code": -32601, "message": "unknown method"})
