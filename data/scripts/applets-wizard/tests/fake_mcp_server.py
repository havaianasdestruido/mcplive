#!/usr/bin/env python3
"""Servidor MCP stdio falso para teste: initialize + tools/list + tools/call."""
import json
import sys

for line in sys.stdin:
    msg = json.loads(line)
    if "id" not in msg:
        continue
    method, mid = msg.get("method"), msg["id"]
    if method == "initialize":
        result = {"protocolVersion": "2025-11-25",
                  "serverInfo": {"name": "fake-mcplive", "version": "0"}}
    elif method == "tools/list":
        result = {"tools": [{"name": "edit_workflow"}]}
    elif method == "tools/call":
        args = msg["params"]["arguments"]
        if args.get("action") == "explode":
            result = {"isError": True,
                      "content": [{"type": "text", "text": "boom de propósito"}]}
        else:
            # notificação no meio, para provar que o cliente ignora
            print(json.dumps({"jsonrpc": "2.0", "method": "notifications/progress",
                              "params": {"progress": 0.5}}), flush=True)
            result = {"structuredContent": {"applied": True,
                                            "echo": msg["params"]}}
    else:
        print(json.dumps({"jsonrpc": "2.0", "id": mid,
                          "error": {"code": -32601, "message": "sem método"}}),
              flush=True)
        continue
    print(json.dumps({"jsonrpc": "2.0", "id": mid, "result": result}), flush=True)
