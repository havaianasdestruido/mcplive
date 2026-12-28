#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Minimal mock MCP stdio server implementing the Phase 0-3 contract.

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
- Phase 3: app_status mode/clients/revision; resources/subscribe +
  unsubscribe (legacy) and subscriptions/listen (modern) with
  notifications/resources/updated on revision change; destructive
  confirmation via elicitation/create when the client declared the
  elicitation capability, confirm_token fallback otherwise.

Logs go to stderr only. Stdout carries NDJSON JSON-RPC and nothing
else -- the same discipline the real server must keep.

Negative-test flags (used by selftest.py to prove the harness bites):
  --pollute   print a non-JSON line to stdout at startup
  --bad-id    answer every request with a wrong id
"""

import base64
import binascii
import json
import os
import sys
import uuid

LEGACY_VERSIONS = ["2025-11-25", "2025-06-18", "2025-03-26"]
MODERN_VERSION = "2026-07-28"
SERVER_INFO = {"name": "mcplive", "version": "0.1.0-mock"}
CAPABILITIES = {
    "tools": {"listChanged": False},
    "resources": {"subscribe": True, "listChanged": False},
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
            "clients": {"type": "integer"},
            "revision": {"type": "integer"},
            "projectOpen": {"type": "boolean"},
        },
        "required": ["name", "version", "mode", "clients", "revision",
                     "projectOpen"],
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
# Phase 2 mutation conventions (PROTOCOL.md): every write accepts
# dry_run / expected_revision / confirm_token.
_MUTATION = {"dry_run": {"type": "boolean"},
             "expected_revision": {"type": "integer", "minimum": 0},
             "confirm_token": {"type": "string"}}
TOOLS = [
    APP_STATUS_TOOL,
    _tool("project", "Project info/settings/new/open/save/save_as/close/snapshot (mock).",
          {"action": _ACTION(["info", "settings", "new", "open", "save",
                              "save_as", "close", "snapshot"]),
           "path": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("sequences", "List/get/create/delete/rename/activate sequences (mock).",
          {"action": _ACTION(["list", "get", "create", "delete",
                              "rename", "activate"]),
           "sequence": {"type": "string"}, "name": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}, **_MUTATION}, ["action"]),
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
    _tool("history", "Undo history list/undo/redo (mock).",
          {"action": _ACTION(["list", "undo", "redo"]),
           "limit": {"type": "integer", "minimum": 1},
           "cursor": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("bin_import", "Import media into bin (mock).",
          {"paths": {"type": "array"}, **_MUTATION}, ["paths"]),
    _tool("bin_edit", "Rename/move/remove bin items (mock).",
          {"action": _ACTION(["rename", "move", "remove"]),
           "id": {"type": "string"}, "name": {"type": "string"},
           **_MUTATION}, ["action", "id"]),
    _tool("track_edit", "Add/remove/rename/lock tracks (mock).",
          {"action": _ACTION(["add", "remove", "rename", "lock"]),
           "track": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("guides", "Timeline guides (mock).",
          {"action": _ACTION(["list", "add", "remove"]),
           "frame": {"type": "integer"}, **_MUTATION}, ["action"]),
    _tool("clip_insert", "Insert clip on timeline (mock).",
          {"bin_id": {"type": "string"}, "track_id": {"type": "string"},
           "frame": {"type": "integer"}, "mode": {"type": "string"},
           "sequence_id": {"type": "string"}, **_MUTATION},
          ["bin_id", "track_id", "frame"]),
    _tool("clip_move", "Move timeline clip (mock).",
          {"clip_id": {"type": "string"}, "frame": {"type": "integer"},
           "track_id": {"type": "string"}, "mode": {"type": "string"},
           "sequence_id": {"type": "string"}, **_MUTATION},
          ["clip_id", "frame"]),
    _tool("clip_trim", "Trim timeline clip (mock).",
          {"clip_id": {"type": "string"}, "in_frame": {"type": "integer"},
           "out_frame": {"type": "integer"}, **_MUTATION}, ["clip_id"]),
    _tool("clip_split", "Split timeline clip (mock).",
          {"clip_id": {"type": "string"}, "frame": {"type": "integer"},
           **_MUTATION}, ["clip_id", "frame"]),
    _tool("clip_remove", "Remove timeline clip (mock, destructive).",
          {"clip_id": {"type": "string"}, **_MUTATION}, ["clip_id"]),
    _tool("clip_edit", "Edit clip properties (mock).",
          {"clip_id": {"type": "string"}, **_MUTATION}, ["clip_id"]),
    _tool("snapshot", "Project snapshots (mock).",
          {"action": _ACTION(["create", "list", "restore", "delete"]),
           "label": {"type": "string"}, "id": {"type": "string"},
           **_MUTATION}, ["action"]),
    _tool("timeline_batch", "Atomic batch of timeline operations (mock).",
          {"operations": {"type": "array"}, **_MUTATION}, ["operations"]),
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


# --- Phase 2 mock state: one fake project, revision, undo, tokens ---
STATE = {"projectOpen": False, "revision": 0, "undo": [], "redo": [],
         "sequences": [], "tokens": {}, "subscriptions": set(),
         "elicitation": False, "clients": 1}
PENDING_NOTIFICATIONS = []  # flushed after the current response
MODE = os.environ.get("MCPLIVE_MCP_MODE", "headless")


def notify_revision_changed():
    for uri in sorted(STATE["subscriptions"]):
        PENDING_NOTIFICATIONS.append({
            "jsonrpc": "2.0",
            "method": "notifications/resources/updated",
            "params": {"uri": uri, "revision": STATE["revision"]},
        })
PERMISSIONS = os.environ.get("MCPLIVE_MCP_PERMISSIONS", "edit")
DESTRUCTIVE = {("project", "close"), ("sequences", "delete"),
               ("bin_edit", "remove"), ("clip_remove", None),
               ("track_edit", "remove")}


def _is_destructive(name, args):
    return (name, args.get("action")) in DESTRUCTIVE or \
        (name, None) in DESTRUCTIVE


def run_mutation(name, args, apply_fn, needs_project=True):
    """Mirror of runMutation + permissions contract. Returns
    (structured, is_error, error_text)."""
    if PERMISSIONS == "read-only":
        return None, True, (f"permission denied: server is in read-only "
                            f"mode (MCPLIVE_MCP_PERMISSIONS=read-only); "
                            f"'{name}' is a write tool")
    expected = args.get("expected_revision")
    if expected is not None and expected != STATE["revision"]:
        return None, True, (f"revision_conflict: expected_revision "
                            f"{expected} but current revision is "
                            f"{STATE['revision']}; re-read and retry")
    if needs_project and not STATE["projectOpen"]:
        return None, True, (f"no project is open; open a project before "
                            f"calling '{name}'")
    if _is_destructive(name, args) and not args.get("dry_run"):
        if STATE["elicitation"] and not args.get("confirm_token"):
            # Server->client elicitation; main loop performs the
            # round-trip and re-enters with _elicitation_accepted set.
            if not args.get("_elicitation_accepted"):
                return ({"_elicitation_request": {
                            "message": f"Confirm destructive operation "
                                       f"'{name}' "
                                       f"{args.get('action', '')}?",
                            "requestedSchema": {
                                "type": "object",
                                "properties": {"confirm": {
                                    "type": "boolean"}},
                                "required": ["confirm"]}}},
                        False, None)
        token = args.get("confirm_token")
        if args.get("_elicitation_accepted"):
            pass  # human confirmed via elicitation; no token needed
        elif token not in STATE["tokens"]:
            issued = uuid.uuid4().hex
            STATE["tokens"][issued] = (name, args.get("action"))
            return ({"confirmation_required": True,
                     "confirm_token": issued,
                     "summary": f"{name} {args.get('action', '')} is "
                                f"destructive; repeat the call with "
                                f"confirm_token to proceed"},
                    True, "confirmation_required: destructive operation; "
                          "repeat with confirm_token from "
                          "structuredContent")
        STATE["tokens"].pop(token, None)
    structured, problem = apply_fn(bool(args.get("dry_run")))
    if problem:
        return None, True, problem
    if args.get("dry_run"):
        structured = {**structured, "dry_run": True,
                      "revision": STATE["revision"]}
    else:
        STATE["revision"] += 1
        notify_revision_changed()
        if name != "history":  # undo/redo move entries, not add them
            STATE["undo"].append(name)
            STATE["redo"] = []
        structured = {**structured, "revision": STATE["revision"]}
    return structured, False, None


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

WRITE_TOOLS = {"bin_import", "bin_edit", "track_edit", "guides",
               "clip_insert", "clip_move", "clip_trim", "clip_split",
               "clip_remove", "clip_edit", "timeline_batch"}
WRITE_ACTIONS = {"project": {"new", "open", "save", "save_as", "close",
                             "snapshot"},
                 "sequences": {"create", "delete", "rename", "activate"},
                 "history": {"undo", "redo"}}


def handle_write(name, args):
    """Phase 2 write dispatch; None means not a write call."""
    action = args.get("action")
    if name not in WRITE_TOOLS and action not in WRITE_ACTIONS.get(name, set()):
        return None

    def apply(dry):
        if name == "project" and action in ("new", "open"):
            if not dry:
                STATE["projectOpen"] = True
                STATE["sequences"] = [{"id": "sequence:mock-1",
                                       "name": "Sequence 1"}]
            return {"projectOpen": True, "action": action}, None
        if name == "project" and action == "close":
            if not dry:
                STATE["projectOpen"] = False
                STATE["sequences"] = []
            return {"projectOpen": False}, None
        if name == "sequences" and action == "create":
            seq = {"id": f"sequence:{uuid.uuid4()}",
                   "name": args.get("name", "Sequence")}
            if not dry:
                STATE["sequences"].append(seq)
            return {"sequence": seq}, None
        if name == "history" and action in ("undo", "redo"):
            stack = STATE["undo"] if action == "undo" else STATE["redo"]
            if not stack:
                return None, (f"nothing to {action}: history is empty; "
                              f"make an edit first")
            if not dry:
                label = stack.pop()
                (STATE["redo"] if action == "undo"
                 else STATE["undo"]).append(label)
            return {"action": action}, None
        if name == "timeline_batch":
            ops = args.get("operations") or []
            for index, op in enumerate(ops):
                if not isinstance(op, dict) or \
                        op.get("op") not in WRITE_TOOLS:
                    return None, (f"batch operation {index} is invalid "
                                  f"({op!r}); whole batch rolled back, "
                                  f"nothing was applied")
            return {"applied": 0 if dry else len(ops)}, None
        if name in ("clip_remove", "clip_move", "clip_trim",
                    "clip_split", "clip_edit", "bin_edit"):
            return None, (f"stale_id: "
                          f"{args.get('clip_id') or args.get('id')!r} "
                          f"does not "
                          f"resolve in this project; re-list with "
                          f"timeline_get/bin_list and retry")
        return {"tool": name, "action": action}, None

    needs_project = not (name == "project" and action in ("new", "open"))
    return run_mutation(name, args, apply, needs_project=needs_project)


def handle(message):
    """Return a response dict, or None for notifications."""
    if not isinstance(message, dict) or message.get("jsonrpc") != "2.0" \
            or not isinstance(message.get("method"), str):
        request_id = message.get("id") if isinstance(message, dict) else None
        return error_response(request_id, -32600, "Invalid Request")

    method = message["method"]
    params = message.get("params")
    modern = is_modern(params)
    if modern and isinstance(params, dict):
        meta = params.get("_meta") or {}
        caps = meta.get("io.modelcontextprotocol/clientCapabilities")
        if isinstance(caps, dict) and "elicitation" in caps:
            STATE["elicitation"] = True

    if "id" not in message:  # notification: never answered
        return None
    request_id = message["id"]

    if method == "initialize":
        caps = params.get("capabilities") if isinstance(params, dict) else None
        STATE["elicitation"] = bool(
            isinstance(caps, dict) and "elicitation" in caps)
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
        elicitation_accepted = args.pop("_elicitation_accepted", False)
        problem = validate_args(tool, args)
        if elicitation_accepted:
            args["_elicitation_accepted"] = True
        if problem:
            return tool_result(request_id, None, modern=modern,
                               is_error=True, error_text=problem)
        if name == "app_status":
            status = {"name": "mcplive",
                      "version": SERVER_INFO["version"],
                      "mode": MODE,
                      "clients": STATE["clients"],
                      "projectOpen": STATE["projectOpen"],
                      "revision": STATE["revision"],
                      "permissions": PERMISSIONS}
            return tool_result(request_id, status, modern=modern)
        write = handle_write(name, args)
        if write is not None:
            structured, is_error, error_text = write
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text)
        if name in NEEDS_PROJECT and not STATE["projectOpen"]:
            return tool_result(
                request_id, None, modern=modern, is_error=True,
                error_text=f"no project is open; open a project before "
                           f"calling '{name}'")
        if name == "sequences" and args.get("action") == "list":
            return tool_result(request_id,
                               {"sequences": STATE["sequences"],
                                "revision": STATE["revision"]},
                               modern=modern)
        if name == "history" and args.get("action") == "list":
            return tool_result(request_id,
                               {"entries": STATE["undo"],
                                "canUndo": bool(STATE["undo"]),
                                "canRedo": bool(STATE["redo"])},
                               modern=modern)
        if name == "project" and args.get("action") == "info":
            return tool_result(request_id,
                               {"projectOpen": STATE["projectOpen"],
                                "revision": STATE["revision"]},
                               modern=modern)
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

    if method in ("resources/subscribe", "resources/unsubscribe",
                  "subscriptions/listen"):
        uris = []
        if isinstance(params, dict):
            if isinstance(params.get("uri"), str):
                uris = [params["uri"]]
            for key in ("uris", "resources"):
                if isinstance(params.get(key), list):
                    uris.extend(u for u in params[key]
                                if isinstance(u, str))
        known = {r["uri"] for r in RESOURCES}
        unknown = [u for u in uris if u not in known]
        if not uris or unknown:
            return error_response(
                request_id, -32602,
                f"Invalid params: unknown resource uri(s) "
                f"{unknown or uris}; subscribe to one of "
                f"{sorted(known)}")
        if method == "resources/unsubscribe":
            STATE["subscriptions"].difference_update(uris)
        else:
            STATE["subscriptions"].update(uris)
        return result_response(
            request_id,
            {"subscribed": sorted(STATE["subscriptions"])},
            modern=modern)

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
        # Elicitation round-trip: destructive call asked for human
        # confirmation; send elicitation/create and read the client's
        # response before answering the original request.
        structured = ((response or {}).get("result") or {}).get(
            "structuredContent") or {}
        if "_elicitation_request" in structured:
            sys.stdout.write(json.dumps({
                "jsonrpc": "2.0", "id": "elicitation-1",
                "method": "elicitation/create",
                "params": structured["_elicitation_request"],
            }) + "\n")
            sys.stdout.flush()
            accepted = False
            for reply_line in sys.stdin:
                try:
                    reply = json.loads(reply_line)
                except json.JSONDecodeError:
                    continue
                result = reply.get("result") or {}
                accepted = result.get("action") == "accept" and \
                    (result.get("content") or {}).get("confirm") is True
                break
            if accepted:
                message["params"]["arguments"][
                    "_elicitation_accepted"] = True
                response = handle(message)
            else:
                response = tool_result(
                    message.get("id"), None, is_error=True,
                    error_text="confirmation declined via elicitation; "
                               "nothing was changed")
        if response is None:
            continue
        if bad_id and "id" in response:
            response["id"] = "wrong-id"
        sys.stdout.write(json.dumps(response) + "\n")
        while PENDING_NOTIFICATIONS:
            sys.stdout.write(
                json.dumps(PENDING_NOTIFICATIONS.pop(0)) + "\n")
        sys.stdout.flush()
    log("stdin EOF, exiting")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
