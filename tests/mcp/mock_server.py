#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Minimal mock MCP stdio server implementing the Phase 0 contract.

This is NOT the product. It exists so harness.py can self-test today,
before the C++ server (src/mcp/, agents A1/A2/A3) is built, and so the
golden cases have a reference implementation to be checked against.
Behaviour mirrors PROTOCOL.md "Comportamento mínimo do protocolo":

- initialize (legacy): accepts 2025-11-25 / 2025-06-18 / 2025-03-26,
  answers capabilities.tools + serverInfo.name == "mcplive".
- notifications/initialized (and any notification): no response.
- server/discover (modern): resultType "complete" when the request
  carries _meta io.modelcontextprotocol/protocolVersion 2026-07-28.
- tools/list: only app_status, with inputSchema/outputSchema/annotations.
- tools/call app_status: content + structuredContent + isError false.
- ping (legacy): empty result.
- unknown method: -32601; invalid request: -32600;
  unparseable line: -32700 with id null.
- legacy results have no resultType; modern results do.

Logs go to stderr only. Stdout carries NDJSON JSON-RPC and nothing
else -- the same discipline the real server must keep.

Negative-test flags (used by selftest.py to prove the harness bites):
  --pollute   print a non-JSON line to stdout at startup
  --bad-id    answer every request with a wrong id
"""

import json
import sys

LEGACY_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26"]
MODERN_VERSION = "2026-07-28"
SERVER_INFO = {"name": "mcplive", "version": "0.1.0-mock"}
CAPABILITIES = {"tools": {"listChanged": False}}

APP_STATUS_TOOL = {
    "name": "app_status",
    "description": "Report editor/session status: version, mode, open "
                   "project, active sequence, permissions.",
    "inputSchema": {
        "type": "object",
        "properties": {},
        "additionalProperties": False,
    },
    "outputSchema": {
        "type": "object",
        "properties": {
            "name": {"type": "string"},
            "version": {"type": "string"},
            "mode": {"type": "string"},
            "projectOpen": {"type": "boolean"},
        },
        "required": ["name", "version", "mode", "projectOpen"],
    },
    "annotations": {
        "readOnlyHint": True,
        "destructiveHint": False,
        "idempotentHint": True,
        "openWorldHint": False,
    },
}


def log(message):
    print(f"mock-mcp: {message}", file=sys.stderr, flush=True)


def is_modern(params):
    if not isinstance(params, dict):
        return False
    meta = params.get("_meta")
    if not isinstance(meta, dict):
        return False
    return meta.get("io.modelcontextprotocol/protocolVersion") == MODERN_VERSION


def result_response(request_id, result, modern=False, cacheable=False):
    if modern:
        result = dict(result)
        result["resultType"] = "complete"
        if cacheable:
            result["ttlMs"] = 60000
            result["cacheScope"] = "private"
    return {"jsonrpc": "2.0", "id": request_id, "result": result}


def error_response(request_id, code, message):
    return {
        "jsonrpc": "2.0",
        "id": request_id,
        "error": {"code": code, "message": message},
    }


def handle(message):
    """Return a response dict, or None for notifications."""
    if not isinstance(message, dict) or message.get("jsonrpc") != "2.0" \
            or not isinstance(message.get("method"), str):
        request_id = message.get("id") if isinstance(message, dict) else None
        return error_response(request_id, -32600, "Invalid Request")

    method = message["method"]
    params = message.get("params")
    modern = is_modern(params)

    if "id" not in message:  # notification: never answered
        return None
    request_id = message["id"]

    if method == "initialize":
        requested = params.get("protocolVersion") if isinstance(params, dict) else None
        negotiated = requested if requested in LEGACY_VERSIONS else LEGACY_VERSIONS[0]
        return result_response(request_id, {
            "protocolVersion": negotiated,
            "capabilities": CAPABILITIES,
            "serverInfo": SERVER_INFO,
        })

    if method == "server/discover":
        return result_response(request_id, {
            "supportedVersions": [MODERN_VERSION] + LEGACY_VERSIONS,
            "capabilities": CAPABILITIES,
            "serverInfo": SERVER_INFO,
        }, modern=modern, cacheable=True)

    if method == "tools/list":
        return result_response(request_id, {
            "tools": [APP_STATUS_TOOL],
        }, modern=modern, cacheable=True)

    if method == "tools/call":
        name = params.get("name") if isinstance(params, dict) else None
        if name != "app_status":
            return result_response(request_id, {
                "content": [{"type": "text",
                             "text": f"unknown tool: {name!r}"}],
                "isError": True,
            }, modern=modern)
        status = {
            "name": "mcplive",
            "version": SERVER_INFO["version"],
            "mode": "mock",
            "projectOpen": False,
        }
        return result_response(request_id, {
            "content": [{"type": "text", "text": json.dumps(status)}],
            "structuredContent": status,
            "isError": False,
        }, modern=modern)

    if method == "ping":
        return result_response(request_id, {}, modern=modern)

    return error_response(request_id, -32601, f"Method not found: {method}")


def main(argv):
    pollute = "--pollute" in argv
    bad_id = "--bad-id" in argv
    log("starting (stderr only; stdout is protocol)")
    if pollute:
        # Deliberate stdout pollution for the harness negative test.
        print("mock-mcp starting up, hello stdout!", flush=True)
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            message = json.loads(line)
        except json.JSONDecodeError:
            response = error_response(None, -32700, "Parse error")
            sys.stdout.write(json.dumps(response) + "\n")
            sys.stdout.flush()
            continue
        response = handle(message)
        if response is None:
            continue
        if bad_id and "id" in response:
            response["id"] = "wrong-id"
        sys.stdout.write(json.dumps(response) + "\n")
        sys.stdout.flush()
    log("stdin EOF, exiting")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
