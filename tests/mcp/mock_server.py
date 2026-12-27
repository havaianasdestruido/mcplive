#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Minimal mock MCP stdio server implementing the Phase 0+1 contract.

This is NOT the product. It exists so harness.py can self-test today,
before the C++ server (src/mcp/, agents A1/A2/A3) is built, and so the
golden cases have a reference implementation to be checked against.
Behaviour mirrors PROTOCOL.md "Comportamento mínimo do protocolo":

- initialize (legacy): accepts 2025-11-25 / 2025-06-18 / 2025-03-26,
  answers capabilities.tools + serverInfo.name == "mcplive".
- notifications/initialized (and any notification): no response.
- server/discover (modern): resultType "complete" when the request
  carries _meta io.modelcontextprotocol/protocolVersion 2026-07-28.
- tools/list: app_status + the Phase 1 read tools (names/schemas mirror
  PROTOCOL.md; handlers are stubs), cursor pagination (base64 offset).
- tools/call: argument validation failures and read tools without a
  project are isError results naming the problem; unknown tool is
  -32602 (JSON-RPC), matching the real server since Phase 0.
- resources/list + resources/read for mcplive://project/info and
  mcplive://sequences; unknown uri: -32002 legacy / -32602 modern.
- resources/templates/list and prompts/list: empty arrays.
- completion/complete: empty values, total 0.
- logging/setLevel (legacy): accepted, level validated.
- ping (legacy only): empty result; modern ping is -32601.
- notifications/* (incl. cancelled): never answered.
- unknown method: -32601; invalid request: -32600;
  unparseable line: -32700 with id null.
- legacy results have no resultType; modern results do.

Logs go to stderr only. Stdout carries NDJSON JSON-RPC and nothing
else -- the same discipline the real server must keep.

Negative-test flags (used by selftest.py to prove the harness bites):
  --pollute   print a non-JSON line to stdout at startup
  --bad-id    answer every request with a wrong id
"""

import base64
import binascii
import json
import sys

LEGACY_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26"]
MODERN_VERSION = "2026-07-28"
SERVER_INFO = {"name": "mcplive", "version": "0.1.0-mock"}
CAPABILITIES = {
    "tools": {"listChanged": False},
    "resources": {"subscribe": False, "listChanged": False},
    "prompts": {"listChanged": False},
    "completions": {},
    "logging": {},
}
LOG_LEVELS = ["debug", "info", "notice", "warning",
              "error", "critical", "alert", "emergency"]
PAGE_SIZE = 50  # generous single page, like the real server should use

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


def _tool(name, description, properties=None, required=None):
    schema = {"type": "object", "properties": properties or {},
              "additionalProperties": False}
    if required:
        schema["required"] = required
    return {"name": name, "description": description,
            "inputSchema": schema,
            "annotations": {"readOnlyHint": True, "destructiveHint": False,
                            "idempotentHint": True, "openWorldHint": False}}


_ACTION = lambda values: {"type": "string", "enum": values}  # noqa: E731
TOOLS = [
    APP_STATUS_TOOL,
    _tool("project", "Project info/settings (mock stub).",
          {"action": _ACTION(["info", "settings"])}, ["action"]),
    _tool("sequences", "List/get sequences (mock stub).",
          {"action": _ACTION(["list", "get"]),
           "sequence": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}, ["action"]),
    _tool("bin_list", "List project bin clips (mock stub).",
          {"limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}),
    _tool("timeline_get", "Tracks+clips of a sequence (mock stub).",
          {"sequence": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}),
    _tool("clip_get", "One timeline clip by id (mock stub).",
          {"id": {"type": "string"}}, ["id"]),
    _tool("timeline_find", "Search timeline clips (mock stub).",
          {"query": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}),
    _tool("media_probe", "Probe a media file (mock stub).",
          {"path": {"type": "string"}}, ["path"]),
    _tool("effects_catalog", "List/get effects (mock stub).",
          {"action": _ACTION(["list", "get"]),
           "id": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}, ["action"]),
    _tool("render", "Render presets (mock stub).",
          {"action": _ACTION(["presets"])}, ["action"]),
    _tool("history", "Undo history labels (mock stub).",
          {"action": _ACTION(["list"]),
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}}, ["action"]),
]
TOOLS_BY_NAME = {tool["name"]: tool for tool in TOOLS}
# Read tools that need an open project in the real server; the mock
# never has one, so they answer isError like kdenlive --mcp with no
# project argument. effects_catalog/render presets do not need one.
NEEDS_PROJECT = {"project", "sequences", "bin_list", "timeline_get",
                 "clip_get", "timeline_find", "history"}

RESOURCES = [
    {"uri": "mcplive://project/info", "name": "project-info",
     "title": "Project info", "mimeType": "application/json",
     "description": "Open project summary (mock)."},
    {"uri": "mcplive://sequences", "name": "sequences",
     "title": "Sequences", "mimeType": "application/json",
     "description": "Sequence list (mock)."},
]
RESOURCE_CONTENT = {
    "mcplive://project/info": {"projectOpen": False, "mock": True},
    "mcplive://sequences": {"sequences": [], "mock": True},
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



def tool_result(request_id, structured, modern=False, is_error=False,
                error_text=None):
    text = error_text if is_error else json.dumps(structured)
    result = {"content": [{"type": "text", "text": text}],
              "isError": is_error}
    if structured is not None:
        result["structuredContent"] = structured
    return result_response(request_id, result, modern=modern)


def paginate(items, params):
    """Cursor = base64 decimal offset. Returns (page, next_cursor) or
    None for a malformed cursor. Past-the-end is an empty page."""
    cursor = params.get("cursor") if isinstance(params, dict) else None
    offset = 0
    if cursor is not None:
        try:
            offset = int(base64.b64decode(cursor, validate=True).decode())
        except (binascii.Error, ValueError, UnicodeDecodeError):
            return None
        if offset < 0:
            return None
    page = items[offset:offset + PAGE_SIZE]
    next_cursor = None
    if offset + PAGE_SIZE < len(items):
        next_cursor = base64.b64encode(
            str(offset + PAGE_SIZE).encode()).decode()
    return page, next_cursor


def validate_args(tool, args):
    """Mirror of the ToolRegistry validation contract (required, basic
    types, additionalProperties, enum, minimum/maximum). Returns an
    actionable error string naming the argument, or None."""
    schema = tool["inputSchema"]
    properties = schema.get("properties", {})
    for name in schema.get("required", []):
        if name not in args:
            return (f"missing required argument '{name}' for tool "
                    f"'{tool['name']}'; pass '{name}' and retry")
    for name, value in args.items():
        spec = properties.get(name)
        if spec is None:
            if schema.get("additionalProperties") is False:
                return (f"unknown argument '{name}' for tool "
                        f"'{tool['name']}'; remove '{name}' and retry")
            continue
        want = spec.get("type")
        ok = {"string": isinstance(value, str),
              "integer": isinstance(value, int)
              and not isinstance(value, bool),
              "number": isinstance(value, (int, float))
              and not isinstance(value, bool),
              "boolean": isinstance(value, bool),
              "object": isinstance(value, dict),
              "array": isinstance(value, list)}.get(want, True)
        if not ok:
            return (f"argument '{name}' for tool '{tool['name']}' must "
                    f"be {want}, got {type(value).__name__}")
        if "enum" in spec and value not in spec["enum"]:
            return (f"argument '{name}' for tool '{tool['name']}' must "
                    f"be one of {spec['enum']}, got {value!r}")
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            if "minimum" in spec and value < spec["minimum"]:
                return (f"argument '{name}' for tool '{tool['name']}' "
                        f"must be >= {spec['minimum']}, got {value}")
            if "maximum" in spec and value > spec["maximum"]:
                return (f"argument '{name}' for tool '{tool['name']}' "
                        f"must be <= {spec['maximum']}, got {value}")
    return None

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
        paged = paginate(TOOLS, params)
        if paged is None:
            return error_response(request_id, -32602,
                                  "Invalid params: malformed cursor")
        page, next_cursor = paged
        result = {"tools": page}
        if next_cursor:
            result["nextCursor"] = next_cursor
        return result_response(request_id, result,
                               modern=modern, cacheable=True)

    if method == "tools/call":
        name = params.get("name") if isinstance(params, dict) else None
        args = params.get("arguments") if isinstance(params, dict) else None
        if not isinstance(name, str) or not isinstance(args, dict):
            return error_response(
                request_id, -32602,
                "Invalid params: tools/call needs name and arguments")
        tool = TOOLS_BY_NAME.get(name)
        if tool is None:
            return error_response(request_id, -32602,
                                  f"Unknown tool: {name}")
        problem = validate_args(tool, args)
        if problem:
            return tool_result(request_id, None, modern=modern,
                               is_error=True, error_text=problem)
        if name == "app_status":
            status = {"name": "mcplive",
                      "version": SERVER_INFO["version"],
                      "mode": "mock", "projectOpen": False}
            return tool_result(request_id, status, modern=modern)
        if name in NEEDS_PROJECT:
            return tool_result(
                request_id, None, modern=modern, is_error=True,
                error_text=f"no project is open; open a project before "
                           f"calling '{name}'")
        return tool_result(request_id, {"mock": True, "tool": name},
                           modern=modern)

    if method == "resources/list":
        paged = paginate(RESOURCES, params)
        if paged is None:
            return error_response(request_id, -32602,
                                  "Invalid params: malformed cursor")
        page, next_cursor = paged
        result = {"resources": page}
        if next_cursor:
            result["nextCursor"] = next_cursor
        return result_response(request_id, result,
                               modern=modern, cacheable=True)

    if method == "resources/read":
        uri = params.get("uri") if isinstance(params, dict) else None
        if uri not in RESOURCE_CONTENT:
            # Era-correct not-found code: legacy -32002, modern -32602.
            code = -32602 if modern else -32002
            return error_response(request_id, code,
                                  f"Resource not found: {uri}")
        return result_response(request_id, {"contents": [{
            "uri": uri, "mimeType": "application/json",
            "text": json.dumps(RESOURCE_CONTENT[uri]),
        }]}, modern=modern)

    if method == "resources/templates/list":
        return result_response(request_id, {"resourceTemplates": []},
                               modern=modern, cacheable=True)

    if method == "prompts/list":
        return result_response(request_id, {"prompts": []},
                               modern=modern, cacheable=True)

    if method == "completion/complete":
        return result_response(request_id, {"completion": {
            "values": [], "total": 0, "hasMore": False,
        }}, modern=modern)

    if method == "logging/setLevel":
        level = params.get("level") if isinstance(params, dict) else None
        if level not in LOG_LEVELS:
            return error_response(
                request_id, -32602,
                f"Invalid params: level must be one of {LOG_LEVELS}")
        log(f"logging level set to {level}")
        return result_response(request_id, {}, modern=modern)

    if method == "ping":
        if modern:  # removed in 2026-07-28
            return error_response(request_id, -32601,
                                  "Method not found: ping")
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
