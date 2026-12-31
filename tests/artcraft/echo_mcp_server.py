#!/usr/bin/env python3
"""Fake `<app>-cli mcp` for A15 argument-fuzz tests.

Behaves like a real app: only tool "adjust" exists, anything else is a
JSON-RPC error. Every tools/call received is appended (name + serialized
argument size) to $ECHO_CALL_LOG so tests can prove a hostile call was
never forwarded.
"""
import json, os, sys

LOG = os.environ.get("ECHO_CALL_LOG", "")
for line in sys.stdin:
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if "id" not in msg:
        continue
    method = msg.get("method")
    if method == "initialize":
        result = {"protocolVersion": "2025-06-18", "serverInfo": {"name": "echo-craft"}}
    elif method == "tools/list":
        result = {"tools": [{"name": "adjust", "description": "Adjust image"}]}
    elif method == "tools/call":
        name = msg.get("params", {}).get("name")
        arguments = msg.get("params", {}).get("arguments", {})
        if LOG:
            with open(LOG, "a", encoding="utf-8") as fh:
                fh.write(json.dumps({"name": name,
                                     "argBytes": len(json.dumps(arguments))}) + "\n")
        if name != "adjust":
            print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "error": {
                "code": -32602, "message": f"unknown tool: {name}"}}), flush=True)
            continue
        result = {"content": [{"type": "text", "text": "called adjust"}]}
    else:
        print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "error": {
            "code": -32601, "message": "unknown method"}}), flush=True)
        continue
    print(json.dumps({"jsonrpc": "2.0", "id": msg["id"], "result": result}), flush=True)
