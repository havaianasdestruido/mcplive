#!/usr/bin/env python3
"""Fake mcplive MCP stdio server for tests: initialize, ping, tools/list,
tools/call (echoes arguments as structuredContent; tool 'fail' -> isError).
Also emits a notification before answering tools/call, to prove the client
skips notifications while waiting for its response id.
"""
import json
import sys


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


for line in sys.stdin:
    if not line.strip():
        continue
    msg = json.loads(line)
    method, mid = msg.get("method"), msg.get("id")
    if mid is None:
        continue  # notification
    if method == "initialize":
        result = {"protocolVersion": "2025-11-25",
                  "capabilities": {"tools": {}},
                  "serverInfo": {"name": "fake-mcplive", "version": "0.0.1"}}
    elif method == "ping":
        result = {}
    elif method == "tools/list":
        result = {"tools": [{"name": "trim_clip", "description": "fake trim",
                             "inputSchema": {"type": "object"}}]}
    elif method == "tools/call":
        send({"jsonrpc": "2.0", "method": "notifications/progress",
              "params": {"progress": 0.5}})
        name = msg["params"]["name"]
        if name == "fail":
            result = {"isError": True,
                      "content": [{"type": "text", "text": "boom"}]}
        else:
            result = {"isError": False,
                      "content": [{"type": "text", "text": "ok"}],
                      "structuredContent": {"tool": name,
                                            "echo": msg["params"]["arguments"],
                                            "output": msg["params"]["arguments"].get("output")}}
    else:
        send({"jsonrpc": "2.0", "id": mid,
              "error": {"code": -32601, "message": f"method not found: {method}"}})
        continue
    send({"jsonrpc": "2.0", "id": mid, "result": result})
