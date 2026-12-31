#!/usr/bin/env python3
"""Hostile fake `<app>-cli mcp` server (Phase 27 stability, area A03).

Behaviour selected by HOSTILE_MODE; default is a well-behaved server.
HOSTILE_MARKER: file path used by flaky modes to misbehave only in the
first spawned process. HOSTILE_N: tool count for giant mode.
"""
import json, os, sys, time

MODE = os.environ.get("HOSTILE_MODE", "ok")
MARKER = os.environ.get("HOSTILE_MARKER", "")


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def result(msg, res):
    send({"jsonrpc": "2.0", "id": msg["id"], "result": res})


def first_process():
    if not MARKER:
        return True
    if os.path.exists(MARKER):
        return False
    open(MARKER, "w").write("1")
    return True


FLAKY = MODE == "flaky-silent-first" and first_process()

for line in sys.stdin:
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if "id" not in msg:
        continue
    method = msg.get("method")

    if MODE == "silent" or FLAKY:
        continue  # never reply: client must time out, not hang
    if MODE == "die-on-init" and method == "initialize":
        sys.stderr.write("boom: cannot load model\n")
        sys.stderr.flush()
        os._exit(3)
    if MODE == "invalid-json" and method == "initialize":
        sys.stdout.write("this is not json at all\n")
        sys.stdout.flush()
        continue

    if method == "initialize":
        result(msg, {"protocolVersion": "2025-06-18",
                     "serverInfo": {"name": "hostile-craft"}})
        continue

    if method == "tools/list":
        if MODE == "error-list":
            send({"jsonrpc": "2.0", "id": msg["id"],
                  "error": {"code": -32000, "message": "model not loaded"}})
        elif MODE == "giant":
            n = int(os.environ.get("HOSTILE_N", "50000"))
            result(msg, {"tools": [{"name": f"tool{i}", "description": "d"}
                                   for i in range(n)]})
        elif MODE == "oversize":
            sys.stdout.write('{"jsonrpc":"2.0","id":%d,"result":{"tools":[],"pad":"%s"}}\n'
                             % (msg["id"], "x" * (40 * 1024 * 1024)))
            sys.stdout.flush()
        elif MODE == "die-mid":
            sys.stdout.write('{"jsonrpc":"2.0","id":%d,"result":{"tools":[{"name":"adj'
                             % msg["id"])
            sys.stdout.flush()
            sys.stderr.write("segfault-ish goodbye\n")
            sys.stderr.flush()
            os._exit(3)
        elif MODE == "stderr-flood":
            chunk = "noisy log line from the app, definitely not protocol\n" * 1024
            for _ in range(100):  # ~5 MB, far beyond the pipe buffer
                sys.stderr.write(chunk)
            sys.stderr.flush()
            result(msg, {"tools": [{"name": "adjust"}]})
        elif MODE == "wrong-id-only":
            send({"jsonrpc": "2.0", "id": msg["id"] + 999,
                  "result": {"tools": [{"name": "impostor"}]}})
        elif MODE == "wrong-then-right":
            send({"jsonrpc": "2.0", "id": msg["id"] + 999,
                  "result": {"tools": [{"name": "impostor"}]}})
            result(msg, {"tools": [{"name": "adjust"}]})
        elif MODE == "notify-before":
            # notification + response in one flush/chunk
            sys.stdout.write(json.dumps({"jsonrpc": "2.0",
                                         "method": "notifications/progress",
                                         "params": {"progress": 1}}) + "\n")
            result(msg, {"tools": [{"name": "adjust"}]})
        elif MODE == "server-request-before":
            send({"jsonrpc": "2.0", "id": 777, "method": "ping", "params": {}})
            result(msg, {"tools": [{"name": "adjust"}]})
        elif MODE == "trickle":
            # one byte every 100 ms, never a newline: a per-read timeout
            # would wait forever; a total deadline must fire.
            for _ in range(200):
                sys.stdout.write("x")
                sys.stdout.flush()
                time.sleep(0.1)
        elif MODE == "chunked-ok":
            payload = json.dumps({"jsonrpc": "2.0", "id": msg["id"],
                                  "result": {"tools": [{"name": "adjust"}]}}) + "\n"
            for i in range(0, len(payload), 16):
                sys.stdout.write(payload[i:i + 16])
                sys.stdout.flush()
                time.sleep(0.05)
        elif MODE == "paginate":
            cursor = (msg.get("params") or {}).get("cursor")
            if not cursor:
                result(msg, {"tools": [{"name": "a"}], "nextCursor": "page2"})
            else:
                result(msg, {"tools": [{"name": "b"}]})
        elif MODE == "paginate-loop":
            result(msg, {"tools": [{"name": "a"}], "nextCursor": "same"})
        elif MODE == "result-array":
            send({"jsonrpc": "2.0", "id": msg["id"], "result": [1, 2, 3]})
        elif MODE == "empty-response":
            send({"jsonrpc": "2.0", "id": msg["id"]})
        elif MODE == "bad-tool-entries":
            result(msg, {"tools": [{"name": "adjust"}, "junk", 42,
                                   {"description": "nameless"}, {"name": ""}]})
        else:
            result(msg, {"tools": [{"name": "adjust", "description": "Adjust image"}]})
        continue

    if method == "tools/call":
        if MODE == "call-iserror":
            result(msg, {"content": [{"type": "text", "text": "export failed"}],
                         "isError": True})
            continue
        result(msg, {"content": [{"type": "text",
                                  "text": "called " + msg["params"]["name"]}]})
        continue

    send({"jsonrpc": "2.0", "id": msg["id"],
          "error": {"code": -32601, "message": "unknown method"}})
