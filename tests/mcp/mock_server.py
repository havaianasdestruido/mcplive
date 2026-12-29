#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Minimal mock MCP stdio server implementing the Phase 0-5 contract.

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
- resources/templates/list: empty array; prompts/list+get: the 8
  Phase 5 workflow prompts (PLAN section 7).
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
- Phase 4: effect_edit / transition_edit / keyframes / title_edit /
  subtitles / audio_edit / media_relink / media_proxy with catalog
  parameter validation (invalid value teaches range/type/default),
  persistent effect:/composition: ids, dB/LUFS audio actions and
  relink of missing media. A known clip id exists after project new
  (MOCK_CLIP_ID) so effect/audio flows can target it.
- Phase 5: preview_frame/contact_sheet (MCP image content, base64),
  waveform peaks, qc_report, monitor playhead/selection,
  media_analyze (scenes/silence/beats; transcription gated Phase 6),
  edit_workflow (rough_cut/remove_silences/sync_audio/
  add_transitions_batch/multicam, dry_run plan first), prompts.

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
    "tasks": {"list": {}, "cancel": {}},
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
    _tool("render", "Render presets/start/status/list/cancel (mock).",
          {"action": _ACTION(["presets", "start", "status", "list",
                              "cancel", "validate"]),
           "preset": {"type": "string"},
           "output_path": {"type": "string"},
           "path": {"type": "string"},
           "job_id": {"type": "string"},
           "overwrite": {"type": "boolean"},
           "from_frame": {"type": "integer", "minimum": 0},
           "to_frame": {"type": "integer", "minimum": 0},
           **_MUTATION}, ["action"]),
    _tool("render_presets", "Render preset catalog (mock).",
          {"action": _ACTION(["list", "get"]),
           "id": {"type": "string"}}),
    _tool("jobs", "Job registry list/status/cancel (mock).",
          {"action": _ACTION(["list", "status", "cancel"]),
           "job_id": {"type": "string"}}, ["action"]),
    _tool("interchange", "OTIO export/import (mock).",
          {"action": _ACTION(["export_otio", "import_otio"]),
           "path": {"type": "string"},
           "overwrite": {"type": "boolean"}, **_MUTATION}, ["action"]),
    _tool("transcribe", "Transcription job (mock).",
          {"action": _ACTION(["start", "status", "cancel"]),
           "bin_id": {"type": "string"}, "path": {"type": "string"},
           "language": {"type": "string"},
           "job_id": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("render_validate", "Validate rendered file (mock).",
          {"path": {"type": "string"}}, ["path"]),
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
           "track": {"type": "string"}, "kind": {"type": "string"},
           "name": {"type": "string"}, **_MUTATION}, ["action"]),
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

    _tool("effect_edit", "Add/update/remove/reorder/copy effects, presets, transform/color shortcuts (mock).",
          {"action": _ACTION(["add", "update", "remove", "reorder", "copy",
                              "preset_list", "preset_apply", "preset_save",
                              "set_transform", "set_color"]),
           "clip_id": {"type": "string"}, "effect": {"type": "string"},
           "catalog_id": {"type": "string"},
           "effect_id": {"type": "string"}, "params": {"type": "object"},
           "preset": {"type": "string"}, "name": {"type": "string"},
           "index": {"type": "integer", "minimum": 0},
           "to_index": {"type": "integer", "minimum": 0},
           "to_clip_id": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("transition_edit", "Mix/crossfade and track compositions (mock).",
          {"action": _ACTION(["list", "add_mix", "update_mix",
                              "remove_mix", "add_composition",
                              "update_composition", "remove_composition",
                              "mix", "crossfade", "composition_add",
                              "composition_update", "composition_remove"]),
           "direction": _ACTION(["next", "previous"]),
           "clip_id": {"type": "string"}, "track_id": {"type": "string"},
           "composition_id": {"type": "string"},
           "type": {"type": "string"},
           "frame": {"type": "integer", "minimum": 0},
           "duration_frames": {"type": "integer", "minimum": 1},
           "params": {"type": "object"}, **_MUTATION}, ["action"]),
    _tool("keyframes", "Set/list/remove/move keyframes (mock).",
          {"action": _ACTION(["set", "list", "remove", "move"]),
           "effect_id": {"type": "string"}, "clip_id": {"type": "string"},
           "parameter": {"type": "string"},
           "frame": {"type": "integer", "minimum": 0},
           "to_frame": {"type": "integer", "minimum": 0},
           "value": {"type": "number"},
           "interpolation": _ACTION(["linear", "smooth", "hold"]),
           **_MUTATION}, ["action"]),
    _tool("title_edit", "Create/update editable title clips (mock).",
          {"action": _ACTION(["create", "update"]),
           "text": {"type": "string"},
           "template": _ACTION(["simple", "lower-third", "lower_third"]),
           "subtitle_text": {"type": "string"}, "id": {"type": "string"},
           "font_family": {"type": "string"},
           "font_size": {"type": "integer", "minimum": 1},
           "color": {"type": "string"},
           "position": {"type": "object"},
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "track_id": {"type": "string"},
           "frame": {"type": "integer", "minimum": 0},
           "duration_frames": {"type": "integer", "minimum": 1},
           **_MUTATION}, ["action"]),
    _tool("subtitles", "List/import/export/add/update/remove/style subtitles (mock).",
          {"action": _ACTION(["list", "import", "export", "add", "update",
                              "remove", "style", "from_transcription"]),
           "path": {"type": "string"},
           "format": _ACTION(["srt", "vtt"]),
           "subtitle_id": {"type": "string"}, "text": {"type": "string"},
           "start_frame": {"type": "integer", "minimum": 0},
           "end_frame": {"type": "integer", "minimum": 0},
           "style": {"type": "object"}, **_MUTATION}, ["action"]),
    _tool("audio_edit", "Volume/pan dB, fades, mute/solo, loudness, ducking, extract (mock).",
          {"action": _ACTION(["get", "set_volume", "set_pan", "set_fade",
                              "set_mute", "set_solo", "volume", "pan",
                              "fade_in", "fade_out", "mute", "solo",
                              "loudness_measure", "loudness_adjust",
                              "ducking", "extract_audio"]),
           "clip_id": {"type": "string"}, "track_id": {"type": "string"},
           "db": {"type": "number"}, "frames": {"type": "integer",
                                                 "minimum": 0},
           "target_lufs": {"type": "number"},
           "voice_track_id": {"type": "string"},
           "path": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("media_relink", "Relink one clip or all missing media (mock).",
          {"action": _ACTION(["relink", "relink_all_missing"]),
           "clip_id": {"type": "string"}, "bin_id": {"type": "string"},
           "all_missing": {"type": "boolean"},
           "path": {"type": "string"},
           "search_folder": {"type": "string"}, **_MUTATION}),
    _tool("media_proxy", "Enable/disable/status of media proxies (mock).",
          {"action": _ACTION(["enable", "disable", "status"]),
           "clip_id": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("preview_frame", "Sequence frame as MCP image (mock).",
          {"frame": {"type": "integer", "minimum": 0},
           "sequence_id": {"type": "string"},
           "max_width": {"type": "integer", "minimum": 16, "maximum": 3840},
           "max_height": {"type": "integer", "minimum": 16, "maximum": 3840},
           "scale": {"type": "number"},
           "quality": {"type": "integer", "minimum": 1, "maximum": 100},
           "format": _ACTION(["jpeg", "png"])}, ["frame"]),
    _tool("contact_sheet", "N frames of a range in one image (mock).",
          {"from_frame": {"type": "integer", "minimum": 0},
           "to_frame": {"type": "integer", "minimum": 0},
           "count": {"type": "integer", "minimum": 1, "maximum": 64},
           "cols": {"type": "integer", "minimum": 1, "maximum": 16},
           "clip_id": {"type": "string"},
           "sequence_id": {"type": "string"},
           "thumb_width": {"type": "integer", "minimum": 16, "maximum": 3840}}),
    _tool("waveform", "Waveform peak summary for clip/track (mock).",
          {"clip_id": {"type": "string"}, "track_id": {"type": "string"},
           "start_frame": {"type": "integer", "minimum": 0},
           "end_frame": {"type": "integer", "minimum": 0},
           "buckets": {"type": "integer", "minimum": 1, "maximum": 4096}}),
    _tool("qc_report", "Timeline QC: gaps/flash/missing/clipping (mock).",
          {"sequence_id": {"type": "string"},
           "target_duration_frames": {"type": "integer", "minimum": 0}}),
    _tool("monitor", "Playhead/selection get/set, playback (mock).",
          {"action": _ACTION(["get", "set_playhead", "set_selection",
                              "play", "pause"]),
           "frame": {"type": "integer", "minimum": 0},
           "clip_ids": {"type": "array"}}, ["action"]),
    _tool("media_analyze", "Scenes/silence/beats analysis (mock).",
          {"action": _ACTION(["scenes", "silence", "beats",
                              "transcription"]),
           "clip_id": {"type": "string"}, "bin_id": {"type": "string"},
           "path": {"type": "string"},
           "threshold_db": {"type": "number"},
           "min_silence_frames": {"type": "integer", "minimum": 1},
           "noise_db": {"type": "number"},
           "min_duration": {"type": "number"},
           "threshold": {"type": "number"},
           "sensitivity": {"type": "number"},
           "limit": {"type": "integer", "minimum": 1}},
          ["action"]),
    _tool("edit_workflow", "Compound edits, dry_run plan first (mock).",
          {"action": _ACTION(["remove_silences", "rough_cut",
                              "sync_audio", "add_transitions_batch",
                              "multicam"]),
           "track_id": {"type": "string"}, "clip_id": {"type": "string"},
           "segments": {"type": "array"},
           "threshold_db": {"type": "number"},
           "min_silence_frames": {"type": "integer", "minimum": 1},
           "transition": {"type": "string"},
           "duration_frames": {"type": "integer", "minimum": 1},
           **_MUTATION}, ["action"]),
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
MOCK_CLIP_ID = "clip:00000000-0000-4000-8000-000000000001"
MOCK_TRACK_ID = "track:1"
# Catalog subset with parameter ranges; the real server validates
# against EffectsRepository and must teach range/type/default.
EFFECT_CATALOG = {
    "brightness": {"name": "Brightness", "category": "video",
                   "params": {"level": {"type": "number", "minimum": 0,
                                        "maximum": 4, "default": 1}}},
    "volume": {"name": "Volume", "category": "audio",
               "params": {"gain_db": {"type": "number", "minimum": -60,
                                      "maximum": 24, "default": 0}}},
}
STATE = {"projectOpen": False, "revision": 0, "undo": [], "redo": [],
         "sequences": [], "tokens": {}, "subscriptions": set(),
         "elicitation": False, "clients": 1,
         "effects": {}, "compositions": {}, "keyframes": [],
         "titles": {}, "subtitles": [], "missing": [MOCK_CLIP_ID],
         "proxy": False, "loudness_lufs": -23.0,
         "playhead_frame": 0, "selection": [], "playing": False,
         "jobs": {}}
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
               ("track_edit", "remove"), ("effect_edit", "remove"),
               ("transition_edit", "composition_remove"),
               ("keyframes", "remove"), ("subtitles", "remove")}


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
                error_text=None, extra_content=None):
    text = error_text if is_error else json.dumps(structured)
    content = list(extra_content or [])
    content.append({"type": "text", "text": text})
    result = {"content": content, "isError": is_error}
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
               "clip_remove", "clip_edit", "timeline_batch",
               "effect_edit", "transition_edit", "keyframes",
               "title_edit", "subtitles", "audio_edit", "media_relink",
               "media_proxy"}
# Read actions inside Phase 4 write tools: no revision bump, allowed
# in read-only mode, still need an open project.
READ_ACTIONS = {("effect_edit", "preset_list"), ("keyframes", "list"),
                ("subtitles", "list"),
                ("audio_edit", "loudness_measure"),
                ("media_proxy", "status")}
WRITE_ACTIONS = {"project": {"new", "open", "save", "save_as", "close",
                             "snapshot"},
                 "sequences": {"create", "delete", "rename", "activate"},
                 "history": {"undo", "redo"}}


def _param_problem(effect_id, params):
    """Catalog validation teaching range/type/default, or None."""
    spec = EFFECT_CATALOG[effect_id]["params"]
    for name, value in (params or {}).items():
        if name not in spec:
            return (f"unknown parameter '{name}' for effect "
                    f"'{effect_id}'; valid parameters: "
                    f"{sorted(spec)}")
        rule = spec[name]
        if not isinstance(value, (int, float)) or \
                isinstance(value, bool):
            return (f"parameter '{name}' of effect '{effect_id}' must "
                    f"be {rule['type']} in range "
                    f"{rule['minimum']}..{rule['maximum']} "
                    f"(default {rule['default']}), got {value!r}")
        if value < rule["minimum"] or value > rule["maximum"]:
            return (f"parameter '{name}' of effect '{effect_id}' must "
                    f"be {rule['type']} in range "
                    f"{rule['minimum']}..{rule['maximum']} "
                    f"(default {rule['default']}), got {value}")
    return None


def handle_phase4(name, args):
    """Phase 4 write/read dispatch; None means not a Phase 4 call."""
    if name not in WRITE_TOOLS - {"bin_import", "bin_edit",
                                  "track_edit", "guides",
                                  "clip_insert", "clip_move",
                                  "clip_trim", "clip_split",
                                  "clip_remove", "clip_edit",
                                  "timeline_batch"}:
        return None
    action = args.get("action")
    if (name, action) in READ_ACTIONS:
        if not STATE["projectOpen"]:
            return None, True, (f"no project is open; open a project "
                                f"before calling '{name}'")
        if name == "effect_edit":
            return {"presets": []}, False, None
        if name == "keyframes":
            return {"keyframes": STATE["keyframes"]}, False, None
        if name == "subtitles":
            return {"subtitles": STATE["subtitles"]}, False, None
        if name == "audio_edit":
            return None, True, ("loudness is not measurable (silence?); "
                                "set volume manually with set_volume")
        return {"proxy_enabled": STATE["proxy"]}, False, None

    def apply(dry):
        if name == "effect_edit":
            if action == "add":
                effect = args.get("catalog_id") or args.get("effect")
                if effect not in EFFECT_CATALOG:
                    return None, (f"unknown effect {effect!r}; discover "
                                  f"ids with effects_catalog list")
                problem = _param_problem(effect, args.get("params"))
                if problem:
                    return None, problem
                effect_id = f"effect:{uuid.uuid4()}"
                if not dry:
                    STATE["effects"][effect_id] = {
                        "effect": effect, "clip_id": args.get("clip_id"),
                        "params": args.get("params") or {}}
                return {"effect_id": effect_id, "effect": effect}, None
            if action in ("update", "set_transform", "set_color"):
                entry = STATE["effects"].get(args.get("effect_id"))
                if entry is None and action == "update":
                    return None, (f"stale_id: {args.get('effect_id')!r} "
                                  f"does not resolve; re-read the clip "
                                  f"with clip_get and retry")
                if entry is not None:
                    problem = _param_problem(entry["effect"],
                                             args.get("params"))
                    if problem:
                        return None, problem
                    if not dry:
                        entry["params"].update(args.get("params") or {})
                return {"effect_id": args.get("effect_id"),
                        "action": action}, None
            return {"action": action,
                    "effect_id": args.get("effect_id")}, None
        if name == "transition_edit":
            if action == "list":
                return {"transitions": [], "compositions": []}, None
            if action in ("add_mix", "mix", "crossfade"):
                if action == "add_mix":
                    return None, ("no adjacent clip after this clip on "
                                  "the same track; a same-track mix "
                                  "needs two clips touching at the cut")

                return {"action": action,
                        "duration_frames":
                            args.get("duration_frames", 25)}, None
            if action in ("add_composition", "composition_add"):
                comp_id = f"composition:{uuid.uuid4()}"
                if not dry:
                    STATE["compositions"][comp_id] = dict(args)
                return {"composition_id": comp_id,
                        "type": args.get("type", "composite")}, None
            return {"action": action,
                    "composition_id": args.get("composition_id")}, None
        if name == "keyframes":
            if action == "set":
                entry = STATE["effects"].get(args.get("effect_id"))
                if entry is not None:
                    problem = _param_problem(
                        entry["effect"],
                        {args.get("parameter"): args.get("value")})
                    if problem:
                        return None, problem
                keyframe = {"effect_id": args.get("effect_id"),
                            "parameter": args.get("parameter"),
                            "frame": args.get("frame"),
                            "value": args.get("value"),
                            "interpolation":
                                args.get("interpolation", "linear")}
                if not dry:
                    STATE["keyframes"].append(keyframe)
                return {"keyframe": keyframe}, None
            return {"action": action}, None
        if name == "title_edit":
            if action == "create":
                if not args.get("text"):
                    return None, ("title_edit create needs 'text'; pass "
                                  "the title text and retry")
                bin_id = f"bin:{uuid.uuid4()}"
                if not dry:
                    STATE["titles"][bin_id] = dict(args)
                return {"id": bin_id, "bin_id": bin_id,
                        "template": args.get("template", "simple"),
                        "editable": True}, None
            return {"action": action, "id": args.get("id") or args.get("bin_id"),
                        "bin_id": args.get("bin_id")}, None
        if name == "subtitles":
            if action == "from_transcription":
                return None, ("from_transcription is a Phase 6 job and "
                              "is not available yet; import an SRT/VTT "
                              "file with action 'import' instead")
            if action == "add":
                if (args.get("end_frame") or 0) <= \
                        (args.get("start_frame") or 0):
                    return None, ("subtitle end_frame must be after "
                                  "start_frame (frames are integers at "
                                  "project fps)")
                sub = {"subtitle_id": f"subtitle:{uuid.uuid4()}",
                       "start_frame": args.get("start_frame"),
                       "end_frame": args.get("end_frame"),
                       "text": args.get("text", "")}
                if not dry:
                    STATE["subtitles"].append(sub)
                return {"subtitle": sub}, None
            if action == "export":
                return {"format": args.get("format", "srt"),
                        "path": args.get("path"),
                        "count": len(STATE["subtitles"])}, None
            return {"action": action}, None
        if name == "audio_edit":
            if action in ("volume", "pan", "set_volume", "set_pan"):
                db = args.get("db")
                if action in ("volume", "set_volume") and db is not None and \
                        not -60 <= db <= 24:
                    return None, (f"volume db must be number in range "
                                  f"-60..24 (default 0), got {db}")
                return {"action": action, "db": db}, None
            if action == "loudness_adjust":
                target = args.get("target_lufs", -14.0)
                return {"loudness_lufs": STATE["loudness_lufs"],
                        "target_lufs": target,
                        "gain_db": round(target -
                                         STATE["loudness_lufs"], 2)}, None
            if action == "extract_audio":
                return {"path": args.get("path")}, None
            return {"action": action}, None
        if name == "media_relink":
            if action == "relink_all_missing" or args.get("all_missing"):
                count = len(STATE["missing"])
                if not dry:
                    STATE["missing"] = []
                return {"relinked": count,
                        "search_folder": args.get("search_folder")}, None
            if not dry and args.get("clip_id") in STATE["missing"]:
                STATE["missing"].remove(args["clip_id"])
            return {"clip_id": args.get("clip_id"),
                    "path": args.get("path"), "relinked": 1}, None
        if name == "media_proxy":
            if not dry:
                STATE["proxy"] = action == "enable"
            return {"proxy_enabled": action == "enable"}, None
        if name == "track_edit" and action == "add":
            if not dry:
                STATE["big_tracks"] = STATE.get("big_tracks", 4) + 1
            return {"tool": name, "action": action,
                    "kind": args.get("kind")}, None
        return {"tool": name, "action": action}, None

    return run_mutation(name, args, apply)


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
        if name == "bin_import":
            imported = [{"id": f"bin:{uuid.uuid4()}",
                         "name": str(path).rsplit("/", 1)[-1],
                         "kind": "clip"}
                        for path in (args.get("paths") or [])]
            if not dry:
                STATE.setdefault("bin_items", []).extend(imported)
            return {"imported": imported}, None
        if name == "clip_insert":
            return {"clip_id": f"clip:{uuid.uuid4()}",
                    "bin_id": args.get("bin_id"),
                    "track_id": args.get("track_id"),
                    "frame": args.get("frame")}, None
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


PROMPTS = [
    ("rough_cut", "Assemble a rough cut from bin/clips + target duration + style."),
    ("remove_silences_and_fillers", "Remove silences/fillers safely."),
    ("captions_workflow", "Transcribe, review, style captions."),
    ("vertical_reframe", "Reframe to 9:16 with safe areas."),
    ("qc_before_export", "Run QC and fix findings before export."),
    ("relink_missing_media", "Relink missing media by folder search."),
    ("trailer_from_shots", "Build a trailer from selected shots."),
    ("explain_timeline", "Summarize the timeline for human review."),
]
PROMPT_TEXT = {
    "rough_cut": (
        "Inspect first: app_status, bin_list, timeline_get. Analyze "
        "candidates with media_analyze (scenes/silence). Build the cut "
        "with edit_workflow action=rough_cut and dry_run=true, show "
        "the plan, then apply (one undo step). Verify with "
        "preview_frame/contact_sheet and qc_report; fix what QC "
        "flags. Target duration (frames): {target_duration_frames}."),
}


def prompt_list():
    return [{"name": name, "description": desc,
             "arguments": ([{"name": "target_duration_frames",
                             "description": "Target length in frames",
                             "required": False}]
                           if name == "rough_cut" else [])}
            for name, desc in PROMPTS]


def handle_phase5(name, args):
    """Phase 5 dispatch; None means not a Phase 5 call. Returns
    (structured, is_error, error_text, extra_content)."""
    if name not in ("preview_frame", "contact_sheet", "waveform",
                    "qc_report", "monitor", "media_analyze",
                    "edit_workflow"):
        return None
    if not STATE["projectOpen"]:
        return None, True, (f"no project is open; open a project "
                            f"before calling '{name}'"), None
    # 1x1 red PNG, base64: image content shape, not real rendering.
    png = ("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8"
           "z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==")
    image = [{"type": "image", "data": png, "mimeType": "image/png"}]
    if name == "preview_frame":
        width = args.get("max_width", 640)
        return ({"frame": args["frame"], "width": width,
                 "height": width * 9 // 16, "mime_type": "image/png"},
                False, None, image)
    if name == "contact_sheet":
        if args.get("to_frame", 4) < args.get("from_frame", 0):
            return None, True, ("end_frame must be >= start_frame "
                                "(integer frames); swap them and retry"), None
        count = args.get("count", 12)
        return ({"from_frame": args.get("from_frame", 0),
                 "to_frame": args.get("to_frame", 4), "count": count,
                 "frames": [args.get("from_frame", 0) +
                            i * max(1, (args.get("to_frame", 4) -
                                        args.get("from_frame", 0)) //
                                    max(1, count))
                            for i in range(count)],
                 "mime_type": "image/png"}, False, None, image)
    if name == "waveform":
        buckets = args.get("buckets", 256)
        return ({"buckets": buckets,
                 "peaks": [0.0] * buckets,
                 "clip_id": args.get("clip_id"),
                 "track_id": args.get("track_id")}, False, None, None)
    if name == "qc_report":
        return ({"issues": [], "summary": {"errors": 0, "warnings": 0},
                 "duration_frames": 5}, False, None, None)
    if name == "monitor":
        action = args["action"]
        if action == "set_playhead":
            STATE["playhead_frame"] = args.get("frame", 0)
        elif action == "set_selection":
            STATE["selection"] = args.get("clip_ids") or []
        elif action in ("play", "pause"):
            STATE["playing"] = action == "play"
        return ({"playhead_frame": STATE["playhead_frame"],
                 "selection": STATE["selection"],
                 "playing": STATE["playing"]}, False, None, None)
    if name == "media_analyze":
        action = args["action"]
        if action == "transcription":
            return None, True, ("transcription is a Phase 6 job and "
                                "is not available yet; use scenes/"
                                "silence/beats, or import subtitles "
                                "with subtitles action=import"), None
        if action == "silence":
            return ({"ranges": [], "threshold_db":
                     args.get("threshold_db", -40.0)}, False, None, None)
        if action == "scenes":
            return {"cuts": [{"frame": 0}]}, False, None, None
        return {"beats": []}, False, None, None
    # edit_workflow: mutation, dry_run plan first, one undo step.
    def apply(dry):
        segments = args.get("segments") or []
        if args["action"] == "rough_cut" and not segments:
            return None, ("rough_cut needs segments: a list of "
                          "{bin_id, in_frame, out_frame}; dry_run "
                          "first to see the plan")
        total = sum((s.get("out_frame", 0) - s.get("in_frame", 0) + 1)
                    for s in segments if isinstance(s, dict))
        if not dry:
            STATE["big_clips"] = STATE.get("big_clips", 0) + len(segments)
            STATE["big_end"] = STATE.get("big_end", 0) + total
        return {"action": args["action"],
                "planned_clips": len(segments),
                "end_frame": STATE.get("big_end", 0) + (total if dry else 0),
                "segments": segments}, None
    structured, is_error, error_text = run_mutation(
        name, args, apply)
    return structured, is_error, error_text, None


def handle_phase6(name, args):
    """Phase 6 dispatch; None means not a Phase 6 call."""
    if name not in ("render", "render_presets", "jobs", "interchange",
                    "transcribe", "render_validate"):
        return None
    action = args.get("action")
    presets = [{"id": "mp4-h264", "name": "MP4 H.264"},
               {"id": "webm-vp9", "name": "WebM VP9"}]
    if name == "render_presets" or (name == "render" and action == "presets"):
        return {"presets": presets}, False, None
    if name == "render_validate" or (name == "render" and action == "validate"):
        return {"valid": True, "path": args.get("path"),
                "streams": [{"type": "video"}], "duration_frames": 5}, False, None
    if name in ("render", "transcribe") and action == "start":
        if not STATE["projectOpen"]:
            return None, True, f"no project is open; open a project before calling '{name}'"
        job_id = f"job:{uuid.uuid4()}"
        STATE["jobs"][job_id] = {"job_id": job_id, "kind": name,
                                 "state": "running", "progress": 0.5,
                                 "output_path": args.get("output_path")}
        return {"job_id": job_id, "state": "running",
                "output_path": args.get("output_path")}, False, None
    if name == "jobs" and action == "list":
        return {"jobs": list(STATE["jobs"].values())}, False, None
    if action in ("status", "cancel") or name == "jobs":
        job = STATE["jobs"].get(args.get("job_id"))
        if job is None:
            return None, True, (f"unknown job {args.get('job_id')!r}; "
                                f"list jobs with jobs action=list")
        if action == "cancel":
            job["state"] = "cancelled"
        elif job["state"] == "running":
            job["state"] = "done"; job["progress"] = 1.0
        return dict(job), False, None
    if name == "render" and action == "list":
        return {"jobs": list(STATE["jobs"].values())}, False, None
    if name == "interchange":
        if not STATE["projectOpen"]:
            return None, True, "no project is open; open a project before calling 'interchange'"
        return {"action": action, "path": args.get("path"),
                "dry_run": bool(args.get("dry_run")),
                "clips": 1}, False, None
    return {"action": action}, False, None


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
        phase6 = handle_phase6(name, args)
        if phase6 is not None:
            structured, is_error, error_text = phase6
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text)
        phase5 = handle_phase5(name, args)
        if phase5 is not None:
            structured, is_error, error_text, extra = phase5
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text,
                               extra_content=extra)
        write = handle_phase4(name, args)
        if write is None:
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
        if name in ("timeline_get", "bin_list"):
            items = ([{"id": f"clip:{i}"} for i in
                      range(STATE.get("big_clips", 0))]
                     if name == "timeline_get"
                     else STATE.get("bin_items", []))
            limit = args.get("limit") or 200
            cur = args.get("cursor")
            try:
                off = int(cur) if cur else 0
                if off < 0: raise ValueError
            except (TypeError, ValueError):
                return tool_result(request_id, None, modern=modern,
                    is_error=True, error_text="cursor invalid; pass "
                    "next_cursor verbatim or omit cursor")
            page = items[off:off + limit]
            nxt = str(off + limit) if off + limit < len(items) else None
            out = {"total_items": len(items), "total": len(items),
                   "returned_items": len(page), "count": len(page),
                   "next_cursor": nxt, "items": page,
                   "track_count": STATE.get("big_tracks", 4),
                   "clip_count": STATE.get("big_clips", 0),
                   "tracks": []}
            return tool_result(request_id, out, modern=modern)
        if name == "effects_catalog" and args.get("action") == "list":
            allfx = [{"id": f"fx{i}", "name": f"Effect {i}"}
                     for i in range(12)]
            limit = args.get("limit") or 50
            cur = args.get("cursor")
            try:
                off = int(cur) if cur else 0
                if off < 0: raise ValueError
            except (TypeError, ValueError):
                return tool_result(request_id, None, modern=modern,
                    is_error=True, error_text="Invalid cursor: pass "
                    "nextCursor verbatim or omit cursor")
            out = {"effects": allfx[off:off + limit],
                   "total": len(allfx), "offset": off}
            if off + limit < len(allfx):
                out["nextCursor"] = str(off + limit)
            return tool_result(request_id, out, modern=modern)
        if name == "effects_catalog":
            if args.get("action") == "get":
                effect = EFFECT_CATALOG.get(args.get("id"))
                if effect is None:
                    return tool_result(
                        request_id, None, modern=modern, is_error=True,
                        error_text=f"unknown effect {args.get('id')!r}; "
                                   f"use effects_catalog list")
                return tool_result(request_id,
                                   {"id": args["id"], **effect},
                                   modern=modern)
            return tool_result(request_id, {"effects": [
                {"id": key, **value}
                for key, value in EFFECT_CATALOG.items()]},
                modern=modern)
        return tool_result(request_id, {"mock": True, "tool": name},
                           modern=modern)

    if method == "tasks/list":
        return result_response(request_id,
                               {"tasks": list(STATE["jobs"].values())},
                               modern=modern)
    if method in ("tasks/get", "tasks/cancel"):
        task_id = params.get("taskId") if isinstance(params, dict) else None
        job = STATE["jobs"].get(task_id)
        if job is None:
            return error_response(request_id, -32602,
                                  f"Unknown task: {task_id}")
        if method == "tasks/cancel":
            job["state"] = "cancelled"
        return result_response(request_id, dict(job), modern=modern)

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
        return result_response(request_id, {"prompts": prompt_list()},
                               modern=modern, cacheable=True)

    if method == "prompts/get":
        pname = params.get("name") if isinstance(params, dict) else None
        pargs = params.get("arguments") if isinstance(params, dict) else {}
        known = dict(PROMPTS)
        if pname not in known:
            return error_response(
                request_id, -32602,
                f"Invalid params: unknown prompt {pname!r}; use "
                f"prompts/list ({sorted(known)})")
        text = PROMPT_TEXT.get(
            pname,
            f"{known[pname]} Inspect first (app_status/timeline_get), "
            f"plan with dry_run=true, apply, then verify with "
            f"preview_frame and qc_report.")
        for key, value in (pargs or {}).items():
            text = text.replace("{" + key + "}", str(value))
        return result_response(request_id, {
            "description": known[pname],
            "messages": [{"role": "user",
                          "content": {"type": "text", "text": text}}],
        }, modern=modern)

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
            notif = params.get("notifications")
            if isinstance(notif, dict) and isinstance(
                    notif.get("resourceSubscriptions"), list):
                uris.extend(u for u in notif["resourceSubscriptions"]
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
        if method == "subscriptions/listen":
            PENDING_NOTIFICATIONS.append({
                "jsonrpc": "2.0",
                "method": "notifications/subscriptions/acknowledged",
                "params": {
                    "_meta": {"io.modelcontextprotocol/subscriptionId":
                              request_id},
                    "notifications": {"resourceSubscriptions": uris}}})
        if method == "subscriptions/listen":
            return None  # long-lived: ack only, no immediate result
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
            while PENDING_NOTIFICATIONS:
                sys.stdout.write(
                    json.dumps(PENDING_NOTIFICATIONS.pop(0)) + "\n")
            sys.stdout.flush()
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
