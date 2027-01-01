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
           "format": {"type": "string",
                      "enum": ["mp4", "mkv", "webm", "mov", "mp3", "wav"]},
           "params": {"type": "object"},
           "export": {"type": "object"},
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
    _tool("models", "AI models and Python dependencies (mock).",
          {"action": _ACTION(["list", "status", "download",
                              "install_deps", "cancel", "remove",
                              "verify", "cache"]),
           "model_id": {"type": "string"},
           "job_id": {"type": "string"},
           "feature": {"type": "string"},
           "include_deps": {"type": "boolean"},
           "cleanup": {"type": "string",
                       "enum": ["partials", "quarantine", "all"]},
           "older_than_days": {"type": "integer", "minimum": 0},
           "dry_run": {"type": "boolean"},
           "confirm_token": {"type": "string"}}, ["action"]),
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
          {"action": _ACTION(["add", "remove", "rename", "set_locked",
                              "set_muted", "set_hidden", "move"]),
           "track_id": {"type": "string"}, "track": {"type": "string"},
           "kind": _ACTION(["audio", "video", "subtitle"]),
           "name": {"type": "string"}, "locked": {"type": "boolean"},
           "muted": {"type": "boolean"}, "hidden": {"type": "boolean"},
           "direction": _ACTION(["up", "down"]), **_MUTATION}, ["action"]),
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
           "sequence_id": {"type": "string"},
           "effect_id": {"type": "string"}, "clip_id": {"type": "string"},
           "parameter": {"type": "string"},
           "frame": {"type": "integer", "minimum": 0},
           "to_frame": {"type": "integer", "minimum": 0},
           "value": {"description": "number, or rect/point string"},
           "limit": {"type": "integer", "minimum": 1, "maximum": 10000},
           "offset": {"type": "integer", "minimum": 0},
           "interpolation": _ACTION(
               ["linear", "smooth", "smooth_natural", "hold",
                "bounce_in", "bounce_out", "cubic_in", "cubic_out",
                "exponential_in", "exponential_out", "circular_in",
                "circular_out", "elastic_in", "elastic_out"]),
           **_MUTATION}, ["action", "clip_id"]),
    _tool("title_edit", "Create/update/get editable title clips (mock).",
          {"action": _ACTION(["create", "update", "get"]),
           "id": {"type": "string"}, "text": {"type": "string"},
           "subtitle_text": {"type": "string"},
           "template": _ACTION(["simple", "lower-third"]),
           "name": {"type": "string"},
           "duration_frames": {"type": "integer", "minimum": 1,
                               "maximum": 360000},
           "folder_id": {"type": "string"},
           "font_family": {"type": "string"},
           "font_size": {"type": "number", "minimum": 8, "maximum": 400},
           "bold": {"type": "boolean"}, "italic": {"type": "boolean"},
           "color": {"type": "string"},
           "outline_color": {"type": "string"},
           "outline_width": {"type": "number", "minimum": 0,
                             "maximum": 20},
           "background_color": {"type": "string"},
           "position": _ACTION(["center", "top", "bottom", "lower-left"]),
           "position_x": {"type": "number", "minimum": 0, "maximum": 1},
           "position_y": {"type": "number", "minimum": 0, "maximum": 1},
           **_MUTATION}, ["action"]),
    _tool("subtitles", "List/import/export/add/update/remove/style subtitles (mock).",
          {"action": _ACTION(["list", "import", "export", "add", "update",
                              "remove", "style", "from_transcription"]),
           "sequence_id": {"type": "string"},
           "path": {"type": "string"},
           "format": _ACTION(["srt", "vtt"]),
           "overwrite": {"type": "boolean"},
           "offset_frames": {"type": "integer", "minimum": -1000000,
                             "maximum": 1000000},
           "subtitle_id": {"type": "string"}, "text": {"type": "string"},
           "start_frame": {"type": "integer", "minimum": 0,
                           "maximum": 100000000},
           "end_frame": {"type": "integer", "minimum": 0,
                         "maximum": 100000000},
           "layer": {"type": "integer", "minimum": 0, "maximum": 16},
           "style_name": {"type": "string"},
           "font_name": {"type": "string"},
           "font_size": {"type": "number", "minimum": 4, "maximum": 200},
           "primary_color": {"type": "string"},
           "outline_color": {"type": "string"},
           "back_color": {"type": "string"},
           "bold": {"type": "boolean"}, "italic": {"type": "boolean"},
           "alignment": {"type": "integer", "minimum": 1, "maximum": 9},
           "margin_v": {"type": "integer", "minimum": 0, "maximum": 500},
           "outline": {"type": "number", "minimum": 0, "maximum": 20},
           "limit": {"type": "integer", "minimum": 1, "maximum": 5000},
           "cursor": {"type": "string"}, **_MUTATION}, ["action"]),
    _tool("audio_edit", "Volume/pan dB, fades, mute/solo, loudness, ducking, extract (mock).",
          {"action": _ACTION(["get", "set_volume", "set_pan", "set_fade",
                              "set_mute", "set_solo",
                              "loudness_measure", "loudness_adjust",
                              "ducking", "extract_audio"]),
           "sequence_id": {"type": "string"},
           "clip_id": {"type": "string"}, "track_id": {"type": "string"},
           "db": {"type": "number", "minimum": -100, "maximum": 50},
           "pan": {"type": "number", "minimum": -1, "maximum": 1},
           "fade_in_frames": {"type": "integer", "minimum": 0},
           "fade_out_frames": {"type": "integer", "minimum": 0},
           "muted": {"type": "boolean"}, "solo": {"type": "boolean"},
           "target_lufs": {"type": "number", "minimum": -50,
                           "maximum": -10},
           "amount_db": {"type": "number", "minimum": -30, "maximum": 0},
           "attack_frames": {"type": "integer", "minimum": 0,
                             "maximum": 250},
           "release_frames": {"type": "integer", "minimum": 0,
                              "maximum": 250},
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

    # --- Phase 15 (appended): ai_* model tools. Contract pinned by
    # golden 69-84: action backends/start/status/result/cancel
    # (ai_models: list/backends/download); local first, cloud only
    # with allow_cloud:true opt-in; dry_run returns a plan and runs
    # nothing; with no backend/model installed start/download fail
    # honestly with structuredContent.code == "no_backend" (never a
    # fake job), cloud without opt-in with "cloud_opt_in_required".
    # Conditional requirements (target_language, text, prompt, ...)
    # are handler-taught, not schema-required, because backends/
    # status calls must not need them.
    # Registered before the ai_* block in production (factory order);
    # stubs here keep mock tools/list pagination aligned with the
    # real server (golden 69 page split). ArtCraft registers after
    # the ai_* block in production, so it is not a stub here.
    _tool("scripts", "Python applets/scripts (mock stub).",
          {"action": {"type": "string"}}, ["action"]),
    _tool("media_search", "Online media search (mock stub).",
          {"query": {"type": "string"}}, []),
    _tool("media_download", "Online media download (mock stub).",
          {"url": {"type": "string"}}, []),
    _tool("ai_models", "AI model catalog (mock).",
          {"action": _ACTION(["catalog", "list", "status", "download",
                              "remove"]),
           "capability": {"type": "string"},
           "model_id": {"type": "string"},
           "local_only": {"type": "boolean"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "force": {"type": "boolean"},
           "confirm_token": {"type": "string"}}, ["action"]),
    _tool("ai_translate", "Subtitle/text translation job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"}, "text": {"type": "string"},
           "source_language": {"type": "string"},
           "target_language": {"type": "string"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "segments": {"type": "array"},
           "start_frame": {"type": "integer"},
           "end_frame": {"type": "integer"},
           "source_layer": {"type": "integer"},
           "sequence_id": {"type": "string"},
           "layer": {"type": "integer"},
           "style_name": {"type": "string"},
           "confirm_token": {"type": "string"},
           "expected_revision": {"type": "integer"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_voice", "Dubbing/voice-cloning job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"}, "text": {"type": "string"},
           "voice_id": {"type": "string"}, "voice": {"type": "string"},
           "segments": {"type": "array"},
           "destination": {"type": "string"},
           "allow_model_download": {"type": "boolean"},
           "consent_statement": {"type": "string"},
           "voice_cloning_consent": {"type": "boolean"},
           "reference_audio_path": {"type": "string"},
           "output_path": {"type": "string"},
           "overwrite": {"type": "boolean"},
           "confirm_token": {"type": "string"},
           "expected_revision": {"type": "integer"},
           "language": {"type": "string"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_matting", "Background-removal/matting job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "background": {"type": "string"},
           "edge_mode": {"type": "string"},
           "alpha_threshold": {"type": "number"},
           "feather_px": {"type": "number"},
           "start_frame": {"type": "integer"},
           "end_frame": {"type": "integer"},
           "output_format": {"type": "string"},
           "output_path": {"type": "string"},
           "add_to_bin": {"type": "boolean"},
           "overwrite": {"type": "boolean"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_upscale", "Upscale/restoration job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "scale": {"type": "number", "minimum": 1, "maximum": 4},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_stabilize", "Stabilization job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "smoothness": {"type": "integer", "minimum": 0,
                          "maximum": 100},
           "shakiness": {"type": "integer"},
           "accuracy": {"type": "integer"},
           "output_mode": {"type": "string"},
           "crop_mode": {"type": "string"},
           "rolling_shutter": {"type": "boolean"},
           "in_frame": {"type": "integer"},
           "out_frame": {"type": "integer"},
           "output_path": {"type": "string"},
           "analysis_path": {"type": "string"},
           "sequence_id": {"type": "string"},
           "confirm_token": {"type": "string"},
           "expected_revision": {"type": "integer"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_detect", "Scene/object/face detection job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "kind": _ACTION(["scenes", "objects", "faces"]),
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_silence", "AI silence-removal analysis job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "threshold": {"type": "number", "minimum": 0,
                         "maximum": 1},
           "noise_db": {"type": "number", "minimum": -90,
                        "maximum": 0},
           "min_silence_frames": {"type": "integer", "minimum": 1},
           "min_speech_frames": {"type": "integer"},
           "padding_frames": {"type": "integer"},
           "vad_aggressiveness": {"type": "integer"},
           "model_path": {"type": "string"},
           "sequence_id": {"type": "string"},
           "ripple_all_tracks": {"type": "boolean"},
           "refresh": {"type": "boolean"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_separate", "Audio stem separation job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "stems": {"type": "array",
                     "items": {"type": "string"}},
           "format": {"type": "string"},
           "device": {"type": "string"},
           "output_dir": {"type": "string"},
           "add_to_bin": {"type": "boolean"},
           "in_frame": {"type": "integer"},
           "out_frame": {"type": "integer"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_denoise", "Audio/video denoise job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "strength": {"type": "number", "minimum": 0, "maximum": 1},
           "mix": {"type": "number"},
           "output_path": {"type": "string"},
           "add_to_bin": {"type": "boolean"},
           "overwrite": {"type": "boolean"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_colorize", "Colorization job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "strength": {"type": "number", "minimum": 0, "maximum": 1},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_interpolate", "Frame interpolation job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "bin_id": {"type": "string"}, "clip_id": {"type": "string"},
           "path": {"type": "string"},
           "factor": {"type": "integer", "minimum": 2, "maximum": 8},
           "allow_fallback": {"type": "boolean"},
           "output_path": {"type": "string"},
           "add_to_bin": {"type": "boolean"},
           "overwrite": {"type": "boolean"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_generate", "Image/video generation job (mock).",
          {"action": _ACTION(["backends", "start", "status", "result",
                              "cancel"]),
           "prompt": {"type": "string"},
           "negative_prompt": {"type": "string"},
           "width": {"type": "integer"}, "height": {"type": "integer"},
           "seed": {"type": "integer"}, "steps": {"type": "integer"},
           "cfg_scale": {"type": "number"},
           "max_cost_usd": {"type": "number"},
           "output_path": {"type": "string"},
           "overwrite": {"type": "boolean"},
           "add_to_bin": {"type": "boolean"},
           "confirm_token": {"type": "string"},
           "kind": _ACTION(["image", "video"]),
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    _tool("ai_search", "Semantic bin search (mock).",
          {"action": _ACTION(["backends", "index", "status", "query",
                              "cancel"]),
           "text": {"type": "string"},
           "top_k": {"type": "integer", "minimum": 1,
                     "maximum": 200},
           "min_score": {"type": "number"},
           "allow_fallback": {"type": "boolean"},
           "bin_ids": {"type": "array",
                       "items": {"type": "string"}},
           "paths": {"type": "array",
                     "items": {"type": "string"}},
           "interval_seconds": {"type": "number"},
           "max_frames_per_clip": {"type": "integer"},
           "force_reindex": {"type": "boolean"},
           "model": {"type": "string"}, "backend": {"type": "string"},
           "allow_cloud": {"type": "boolean"},
           "dry_run": {"type": "boolean"},
           "job_id": {"type": "string"}}, ["action"]),
    # Phase 19: live agentic mode glue (enable/disable/pause/resume/
    # status/events); mutations while enabled push one
    # notifications/agentic/event after their response.
    _tool("agentic", "Live agentic mode (mock).",
          {"action": _ACTION(["enable", "disable", "pause", "resume",
                              "status", "events"]),
           "speed": {"type": "string"},
           "limit": {"type": "integer", "minimum": 1, "maximum": 500}},
          ["action"]),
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
    "qtblend": {"name": "Transform", "category": "video",
                "params": {"rect": {"type": "rect"}}},
    # audiopan start: display 0..1000 factor 1000, raw MLT value 0..1;
    # keyframe validation uses the raw range (a12).
    "audiopan": {"name": "Audio Pan", "category": "audio",
                 "params": {"start": {"type": "number", "minimum": 0,
                                      "maximum": 1, "default": 0.5}}},
}
STATE = {"projectOpen": False, "revision": 0, "undo": [], "redo": [],
         "sequences": [], "tokens": {}, "subscriptions": set(),
         "elicitation": False, "clients": 1,
         "effects": {}, "compositions": {}, "keyframes": [],
         "titles": {}, "subtitles": [], "missing": [MOCK_CLIP_ID],
         "proxy": False, "loudness_lufs": -23.0,
         "tracks": [], "audio": {}, "clips": [],
         "subtitle_styles": {}, "next_subtitle_id": 1,
         "exported_paths": set(),
         "playhead_frame": 0, "selection": [], "playing": False,
         "jobs": {},
         "agentic": {"enabled": False, "paused": False,
                     "speed": "realtime", "trail": []}}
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
               ("keyframes", "remove"), ("subtitles", "remove"),
               ("audio_edit", "extract_audio")}


def _is_destructive(name, args):
    # subtitles export is destructive only when overwriting a file
    # that exists (a02); the mock tracks exports instead of the fs.
    if name == "subtitles" and args.get("action") == "export":
        return bool(args.get("overwrite")) and \
            args.get("path") in STATE["exported_paths"]
    return (name, args.get("action")) in DESTRUCTIVE or \
        (name, None) in DESTRUCTIVE


_SNAPSHOT_KEYS = ("effects", "compositions", "keyframes", "titles",
                  "subtitles", "subtitle_styles", "tracks", "audio",
                  "clips", "missing", "proxy")


def _snapshot():
    import copy
    return {k: copy.deepcopy(STATE.get(k)) for k in _SNAPSHOT_KEYS}


def _restore(snap):
    import copy
    for k, v in (snap or {}).items():
        STATE[k] = copy.deepcopy(v)


def run_mutation(name, args, apply_fn, needs_project=True):
    """Mirror of runMutation + permissions contract. Returns
    (structured, is_error, error_text)."""
    agentic = STATE["agentic"]
    if agentic["enabled"] and agentic["paused"] and \
            not args.get("dry_run"):
        return ({"code": "agentic_paused", "retryable": True}, True,
                "agentic_paused: agentic mode is paused by the human; "
                f"'{name}' was not applied. Retry after resume "
                "(agentic action \"resume\").")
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
    before = _snapshot()
    structured, problem = apply_fn(bool(args.get("dry_run")))
    if problem:
        _restore(before)  # a failed mutation applies nothing (rollback)
        return None, True, problem
    if args.get("dry_run"):
        structured = {**structured, "dry_run": True,
                      "revision": STATE["revision"]}
    else:
        STATE["revision"] += 1
        notify_revision_changed()
        if name != "history":  # undo/redo move entries, not add them
            STATE["undo"].append({"label": name, "before": before,
                                  "after": _snapshot()})
            STATE["redo"] = []
        structured = {**structured, "revision": STATE["revision"]}
        if agentic["enabled"]:
            event = {"tool": name, "action": args.get("action"),
                     "revision": STATE["revision"]}
            agentic["trail"].append(event)
            PENDING_NOTIFICATIONS.append({
                "jsonrpc": "2.0",
                "method": "notifications/agentic/event",
                "params": event})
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
                ("subtitles", "list"), ("title_edit", "get"),
                ("audio_edit", "get"),
                ("audio_edit", "loudness_measure"),
                ("media_proxy", "status")}


def _audio_state(target):
    return STATE["audio"].setdefault(
        target, {"volume_db": None, "volume_keyframed": False,
                 "pan": None, "pan_keyframed": False,
                 "fade_in_frames": 0, "fade_out_frames": 0})


def _audio_json(target):
    return {"target": target, **_audio_state(target)}


def _title_json(title):
    texts = [{"text": title["text"]}]
    if title.get("subtitle_text"):
        texts.append({"text": title["subtitle_text"]})
    return {"id": title["id"], "name": title["name"], "kind": "title",
            "duration_frames": title["duration_frames"],
            "text": title["text"], "texts": texts,
            "text_item_count": len(texts)}


def _track(track_id):
    return next((t for t in STATE["tracks"] if t["id"] == track_id), None)
WRITE_ACTIONS = {"project": {"new", "open", "save", "save_as", "close",
                             "snapshot"},
                 "sequences": {"create", "delete", "rename", "activate"},
                 "history": {"undo", "redo"}}


def _rect_problem(value):
    """None for a valid rect string, else a teaching problem (a04)."""
    if not isinstance(value, str):
        return "value must be a rect string 'x y w h opacity'"
    parts = value.split()
    if len(parts) not in (4, 5):
        return "value rect must have 4-5 components 'x y w h opacity'"
    try:
        nums = [float(x) for x in parts]
    except ValueError:
        return "value rect components must be finite numbers"
    import math
    if not all(math.isfinite(x) and abs(x) <= 1e6 for x in nums):
        return "value rect components must be finite numbers"
    if nums[2] <= 0 or nums[3] <= 0:
        return "value rect width/height must be > 0"
    if len(nums) == 5 and not 0 <= nums[4] <= 1:
        return "value rect opacity must be 0..1"
    return None


def _param_problem(effect_id, params):
    """Catalog validation teaching range/type/default, or None."""
    spec = EFFECT_CATALOG[effect_id]["params"]
    for name, value in (params or {}).items():
        if name not in spec:
            return (f"unknown parameter '{name}' for effect "
                    f"'{effect_id}'; valid parameters: "
                    f"{sorted(spec)}")
        rule = spec[name]
        if rule.get("type") == "rect":
            if _rect_problem(value):
                return (f"parameter '{name}' of effect '{effect_id}' "
                        f"must be a rect string 'x y w h opacity'")
            continue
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
                                  "guides",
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
        expected = args.get("expected_revision")
        if expected is not None and expected != STATE["revision"]:
            return None, True, (f"revision_conflict: expected_revision "
                                f"{expected} but current revision is "
                                f"{STATE['revision']}; re-read and retry")
        if name == "effect_edit":
            return {"presets": []}, False, None
        if name == "title_edit":
            for f in ("text", "subtitle_text", "template", "name",
                      "duration_frames", "folder_id", "font_family",
                      "font_size", "bold", "italic", "color",
                      "outline_color", "outline_width",
                      "background_color", "position", "position_x",
                      "position_y"):
                if f in args:
                    return None, True, (f"title_edit get does not accept "
                                        f"'{f}'; pass only id")
            title = STATE["titles"].get(args.get("id"))
            if title is None:
                return None, True, (f"stale_id: {args.get('id')} does "
                                    f"not name a title clip; re-list "
                                    f"with bin_list")
            return {"action": "get", "title": _title_json(title),
                    "revision": STATE["revision"]}, False, None
        if name == "keyframes":
            entries = [k for k in STATE["keyframes"]
                       if (not args.get("clip_id")
                           or k.get("clip_id") == args["clip_id"])
                       and (not args.get("effect_id")
                            or k.get("effect_id") == args["effect_id"])
                       and (not args.get("parameter")
                            or k.get("parameter") == args["parameter"])]
            entries.sort(key=lambda k: k["frame"])
            total = len(entries)
            offset = args.get("offset") or 0
            limit = args.get("limit") or 1000
            page = entries[offset:offset + limit]
            catalog = EFFECT_CATALOG.get(args.get("effect_id") or "", {})
            return {"action": "list", "keyframes": page,
                    "keyframes_total": total,
                    "keyframes_offset": offset,
                    "keyframes_truncated": total > offset + len(page),
                    "keyframable_parameters":
                        sorted(catalog.get("params", {})),
                    "revision": STATE["revision"]}, False, None
        if name == "subtitles":
            return {"action": "list",
                    "subtitles": STATE["subtitles"],
                    "styles": list(STATE["subtitle_styles"].values()),
                    "count": len(STATE["subtitles"]),
                    "max_layer": max([c["layer"] for c in
                                      STATE["subtitles"]], default=0),
                    "locked": False,
                    "revision": STATE["revision"]}, False, None
        if name == "audio_edit" and action == "get":
            target = args.get("clip_id") or args.get("track_id")
            if not target:
                return None, True, ("pass exactly one of clip_id or "
                                    "track_id to say what to read")
            return {"action": "get", "audio": _audio_json(target),
                    "revision": STATE["revision"]}, False, None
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
            clip = next((c for c in STATE["clips"]
                         if c["clip_id"] == args.get("clip_id")), None)
            duration = clip["duration"] if clip else 25
            def _frame_problem(field):
                frame = args.get(field)
                if frame is None:
                    return f"{field} is required for keyframes {action}"
                if frame < 0 or frame >= duration:
                    return (f"{field} {frame} is outside the clip: "
                            f"frames are relative to clip start, valid "
                            f"range 0..{duration - 1}")
                return None
            def _scoped():
                return sorted(
                    [k for k in STATE["keyframes"]
                     if k.get("clip_id") == args.get("clip_id")
                     and k.get("effect_id") == args.get("effect_id")
                     and k.get("parameter") == args.get("parameter")],
                    key=lambda k: k["frame"])
            if action == "set":
                problem = _frame_problem("frame")
                if problem:
                    return None, problem
                if "value" not in args:
                    return None, ("set needs a numeric value (or a "
                                  "string like 'x y w h opacity' for "
                                  "rect parameters) for parameter "
                                  f"{args.get('parameter')!r}")
                catalog_id = args.get("effect_id")
                # effect_id may be effect:<uuid> minted by effect_edit
                entry = STATE["effects"].get(catalog_id)
                if entry is not None:
                    catalog_id = entry["effect"]
                rule = (EFFECT_CATALOG.get(catalog_id, {})
                        .get("params", {}).get(args.get("parameter")))
                value = args["value"]
                if rule is not None and rule.get("type") == "rect":
                    problem = _rect_problem(value)
                    if problem:
                        return None, problem
                elif isinstance(value, bool) or not isinstance(
                        value, (int, float)):
                    return None, (f"value must be a finite number in "
                                  f"range for parameter "
                                  f"{args.get('parameter')!r}, got "
                                  f"{value!r}")
                elif rule is not None and not (
                        rule["minimum"] <= value <= rule["maximum"]):
                    return None, (f"value {value} is outside the range "
                                  f"for parameter "
                                  f"{args.get('parameter')!r}: valid "
                                  f"{rule['minimum']}..{rule['maximum']}"
                                  f", default {rule['default']}")
                existing = next((k for k in _scoped()
                                 if k["frame"] == args["frame"]), None)
                keyframe = {"clip_id": args.get("clip_id"),
                            "effect_id": args.get("effect_id"),
                            "parameter": args.get("parameter"),
                            "frame": args["frame"], "value": value,
                            "interpolation":
                                args.get("interpolation", "linear")}
                if not dry:
                    if existing is not None:
                        existing.update(keyframe)
                    else:
                        STATE["keyframes"].append(keyframe)
                return {"action": "set", "frame": args["frame"],
                        "value": value,
                        "interpolation": keyframe["interpolation"],
                        "existed": existing is not None,
                        "keyframes": _scoped(),
                        "keyframes_total": len(_scoped())}, None
            if action in ("remove", "move"):
                problem = _frame_problem("frame")
                if problem:
                    return None, problem
                existing = next((k for k in _scoped()
                                 if k["frame"] == args["frame"]), None)
                if existing is None:
                    return None, (f"No keyframe at frame "
                                  f"{args['frame']} on "
                                  f"{args.get('parameter')!r}. List "
                                  f"first with action 'list'")
                if action == "remove":
                    if not dry:
                        STATE["keyframes"].remove(existing)
                    return {"action": "remove", "frame": args["frame"],
                            "keyframes": _scoped(),
                            "keyframes_total": len(_scoped())}, None
                problem = _frame_problem("to_frame")
                if problem:
                    return None, problem
                if args["to_frame"] != args["frame"] and any(
                        k["frame"] == args["to_frame"]
                        for k in _scoped()):
                    return None, (f"A keyframe already exists at "
                                  f"to_frame {args['to_frame']}; "
                                  f"remove it first")
                if not dry:
                    existing["frame"] = args["to_frame"]
                return {"action": "move", "frame": args["frame"],
                        "to_frame": args["to_frame"],
                        "keyframes": _scoped(),
                        "keyframes_total": len(_scoped())}, None
            return {"action": action}, None
        if name == "title_edit":
            import re as _re
            def _xml_bad(field, value):
                if value and any(ord(ch) < 32 and ch not in "\n\t"
                                 or ord(ch) in (0xFFFE, 0xFFFF)
                                 for ch in value):
                    return (f"{field} contains characters that are "
                            f"invalid in XML; remove control characters")
                return None
            def _color_bad(field, value):
                if value is not None and not _re.fullmatch(
                        r"#[0-9A-Fa-f]{6}([0-9A-Fa-f]{2})?", value or ""):
                    return f"{field} must be #RRGGBB or #RRGGBBAA"
                return None
            if action == "create":
                if "id" in args:
                    return None, ("title_edit create does not accept "
                                  "'id'; the new title id is returned")
                if not (args.get("text") or "").strip():
                    return None, "title_edit create needs 'text'"
                problem = (_xml_bad("text", args.get("text"))
                           or _xml_bad("subtitle_text",
                                       args.get("subtitle_text"))
                           or _xml_bad("name", args.get("name"))
                           or _color_bad("color", args.get("color"))
                           or _color_bad("background_color",
                                         args.get("background_color")))
                if problem:
                    return None, problem
                if len(args.get("name") or "") > 200:
                    return None, "name must be at most 200 characters"
                template = args.get("template") or "simple"
                if ("background_color" in args
                        and template != "lower-third"):
                    return None, ("background_color needs the "
                                  "lower-third template (simple has "
                                  "no bar)")
                title = {"id": f"bin:{uuid.uuid4()}",
                         "name": args.get("name")
                         or (args["text"][:40]),
                         "template": template,
                         "text": args["text"],
                         "subtitle_text": args.get("subtitle_text") or "",
                         "duration_frames":
                             args.get("duration_frames") or 125}
                if not dry:
                    STATE["titles"][title["id"]] = title
                return {"action": "create", "template": template,
                        "id": title["id"], "bin_id": title["id"],
                        "editable": True,
                        "title": _title_json(title)}, None
            # update
            for f in ("template", "folder_id"):
                if f in args:
                    return None, (f"title_edit update does not accept "
                                  f"'{f}'")
            title = STATE["titles"].get(args.get("id"))
            if title is None:
                return None, (f"stale_id: {args.get('id')} does not "
                              f"name a title clip; re-list with bin_list")
            problem = (_xml_bad("text", args.get("text"))
                       or _xml_bad("subtitle_text",
                                   args.get("subtitle_text"))
                       or _color_bad("color", args.get("color"))
                       or _color_bad("background_color",
                                     args.get("background_color")))
            if problem:
                return None, problem
            if len(args.get("name") or "") > 200:
                return None, "name must be at most 200 characters"
            if ("background_color" in args
                    and title["template"] != "lower-third"):
                return None, ("this title has no background bar item, "
                              "so background_color has nothing to "
                              "recolor")
            edit_fields = ("text", "subtitle_text", "name",
                           "duration_frames", "font_family", "font_size",
                           "bold", "italic", "color", "outline_color",
                           "outline_width", "background_color",
                           "position", "position_x", "position_y")
            changed = any(f in args and args[f] != title.get(f)
                          for f in edit_fields)
            clear_sub = (args.get("subtitle_text") == ""
                         and bool(title.get("subtitle_text")))
            if dry:
                return {"action": "update",
                        "title": _title_json(title),
                        "new_text": args.get("text", title["text"]),
                        "duration_frames": args.get(
                            "duration_frames", title["duration_frames"]),
                        "rich_text_formatting_would_be_removed": False,
                        "subtitle_would_be_cleared": clear_sub}, None
            if not changed:
                return {"action": "update", "changed": False,
                        "id": title["id"],
                        "title": _title_json(title)}, None
            for f in edit_fields:
                if f in args:
                    title[f] = args[f]
            return {"action": "update", "changed": True,
                    "rich_text_formatting_removed": False,
                    "id": title["id"],
                    "title": _title_json(title)}, None
        if name == "subtitles":
            if action == "from_transcription":
                return None, ("from_transcription is a Phase 6 job and "
                              "is not available yet; import an SRT/VTT "
                              "file with action 'import' instead")
            import re as _re
            def _bad_name(field, value):
                if value is not None and _re.search(r"[,\n\r%]", value):
                    return (f"{field} must not contain commas, line "
                            f"breaks or '%' (ASS field injection); "
                            f"got {value!r}")
                return None
            def _cue_problem(start, end, text, style_name):
                if end is None or start is None or end <= start:
                    return (f"end_frame ({end}) must be greater than "
                            f"start_frame ({start}); a cue needs at "
                            f"least 1 frame")
                if not (text or "").strip():
                    return "text must not be empty"
                if any(ord(ch) < 32 and ch not in "\n\t"
                       for ch in text):
                    return "text must not contain control characters"
                return _bad_name("style_name", style_name)
            if action == "add":
                problem = _cue_problem(args.get("start_frame"),
                                       args.get("end_frame"),
                                       args.get("text", ""),
                                       args.get("style_name"))
                if problem:
                    return None, problem
                layer = args.get("layer", 0)
                if any(c["layer"] == layer
                       and c["start_frame"] == args["start_frame"]
                       for c in STATE["subtitles"]):
                    return None, (f"could not add cue at frame "
                                  f"{args['start_frame']} layer {layer}: "
                                  f"another cue already starts there, "
                                  f"or the track is locked")
                cue = {"id": f"subtitle:{STATE['next_subtitle_id']}",
                       "layer": layer,
                       "start_frame": args["start_frame"],
                       "end_frame": args["end_frame"],
                       "duration_frames": args["end_frame"]
                       - args["start_frame"],
                       "text": args.get("text", ""),
                       "style_name": args.get("style_name") or "Default"}
                if dry:
                    return {"would_add": cue}, None
                STATE["next_subtitle_id"] += 1
                STATE["subtitles"].append(cue)
                return {"subtitle": cue,
                        "count": len(STATE["subtitles"])}, None
            if action in ("update", "remove"):
                cue = next((c for c in STATE["subtitles"]
                            if c["id"] == args.get("subtitle_id")), None)
                if cue is None:
                    return None, (f"stale_id: {args.get('subtitle_id')} "
                                  f"does not exist on this sequence. "
                                  f"Re-list with subtitles action list")
                if action == "remove":
                    if dry:
                        return {"subtitle": cue, "would_remove": True}, None
                    STATE["subtitles"].remove(cue)
                    return {"removed": cue["id"],
                            "count": len(STATE["subtitles"])}, None
                new = dict(cue)
                for f in ("start_frame", "end_frame", "text", "layer",
                          "style_name"):
                    if f in args:
                        new[f] = args[f]
                problem = _cue_problem(new["start_frame"],
                                       new["end_frame"], new["text"],
                                       new["style_name"])
                if problem:
                    return None, problem
                if any(c is not cue and c["layer"] == new["layer"]
                       and c["start_frame"] == new["start_frame"]
                       for c in STATE["subtitles"]):
                    return None, ("could not update: target start_frame "
                                  "already holds a cue")
                if dry:
                    return {"subtitle": cue,
                            "would_update": {
                                k: new[k] for k in
                                ("start_frame", "end_frame", "layer",
                                 "text", "style_name")}}, None
                new["duration_frames"] = (new["end_frame"]
                                          - new["start_frame"])
                cue.update(new)
                return {"subtitle": cue}, None
            if action == "style":
                sname = (args.get("style_name") or "Default").strip()
                if not sname:
                    return None, "style_name must not be empty"
                problem = (_bad_name("style_name", sname)
                           or _bad_name("font_name",
                                        args.get("font_name")))
                if problem:
                    return None, problem
                for f in ("primary_color", "outline_color", "back_color"):
                    if f in args and not _re.fullmatch(
                            r"#[0-9A-Fa-f]{6}", args[f] or ""):
                        return None, (f"{f} must be a #RRGGBB hex color "
                                      f"(got {args[f]!r})")
                style = dict(STATE["subtitle_styles"].get(sname) or
                             {"name": sname, "font_name": "Arial",
                              "font_size": 60,
                              "primary_color": "#FFFFFF",
                              "outline_color": "#000000",
                              "back_color": "#000000", "bold": False,
                              "italic": False, "alignment": 2,
                              "margin_v": 40, "outline": 1})
                for f in ("font_name", "font_size", "primary_color",
                          "outline_color", "back_color", "bold",
                          "italic", "alignment", "margin_v", "outline"):
                    if f in args:
                        style[f] = args[f]
                if not dry:
                    STATE["subtitle_styles"][sname] = style
                return {"style": style}, None
            if action == "import":
                path = args.get("path") or ""
                if dry:
                    estimated = 0
                    try:
                        with open(path, encoding="utf-8",
                                  errors="replace") as fh:
                            content = fh.read()
                    except OSError:
                        return None, f"file {path!r} does not exist"
                    estimated = content.count("-->")
                    if not estimated:  # SBV timing lines / ASS dialogue
                        estimated = len(_re.findall(
                            r"(?m)^\d+:\d\d:\d\d[.,]\d+,"
                            r"\d+:\d\d:\d\d[.,]\d+", content))
                    if not estimated:
                        estimated = content.count("\nDialogue:")
                    return {"would_import": {"path": path,
                                             "estimated_cues": estimated},
                            "locked": False}, None
                return {"imported": 0,
                        "count": len(STATE["subtitles"]),
                        "path": path}, None
            if action == "export":
                path = args.get("path") or ""
                fmt = args.get("format") or (
                    "vtt" if path.lower().endswith(".vtt") else "srt")
                out = {"action": "export", "path": path, "format": fmt,
                       "count": len(STATE["subtitles"])}
                if dry:
                    out["would_overwrite"] = \
                        path in STATE["exported_paths"]
                    return out, None
                if (path in STATE["exported_paths"]
                        and not args.get("overwrite")):
                    return None, (f"{path!r} already exists. Pass "
                                  f"overwrite:true to replace it")
                STATE["exported_paths"].add(path)
                return out, None
            return {"action": action}, None
        if name == "audio_edit":
            target = args.get("clip_id") or args.get("track_id")
            if action in ("set_volume", "set_pan"):
                if bool(args.get("clip_id")) == bool(args.get("track_id")):
                    return None, ("pass exactly one of clip_id or "
                                  "track_id to say what to adjust")
                field = "db" if action == "set_volume" else "pan"
                if field not in args:
                    return None, f"{field} is required for {action}"
                st = _audio_state(target)
                replaced = st["volume_keyframed" if field == "db"
                              else "pan_keyframed"]
                if not dry:
                    if field == "db":
                        st["volume_db"] = args["db"]
                        st["volume_keyframed"] = False
                    else:
                        st["pan"] = args["pan"]
                        st["pan_keyframed"] = False
                out = {"action": action, "target": target,
                       "replaced_keyframes": replaced,
                       "audio": _audio_json(target)}
                out["volume_db" if field == "db" else "pan"] = args[field]
                return out, None
            if action == "set_fade":
                if not args.get("clip_id"):
                    return None, "clip_id is required for set_fade"
                if ("fade_in_frames" not in args
                        and "fade_out_frames" not in args):
                    return None, ("pass fade_in_frames and/or "
                                  "fade_out_frames (integer >= 0; "
                                  "0 removes that fade)")
                for f in ("fade_in_frames", "fade_out_frames"):
                    if args.get(f, 0) > 25:
                        return None, (f"fade lengths must be 0..25 frames "
                                      f"(this clip's duration); got "
                                      f"{f}={args[f]}")
                st = _audio_state(args["clip_id"])
                if not dry:
                    for f in ("fade_in_frames", "fade_out_frames"):
                        if f in args:
                            st[f] = args[f]
                return {"action": action, "clip_id": args["clip_id"],
                        "fade_in_frames": st["fade_in_frames"],
                        "fade_out_frames": st["fade_out_frames"],
                        "audio": _audio_json(args["clip_id"])}, None
            if action in ("set_mute", "set_solo"):
                track = _track(args.get("track_id"))
                if track is None:
                    return None, (f"track_id {args.get('track_id')!r} "
                                  f"does not name a track in this "
                                  f"sequence; re-list with timeline_get")
                if track["kind"] != "audio":
                    return None, ("track_id names a video track; "
                                  "mute/solo need an audio track")
                field = "muted" if action == "set_mute" else "solo"
                if field not in args:
                    return None, f"{field} (true/false) is required for {action}"
                value = args[field]
                affected = []
                if not dry:
                    if action == "set_mute":
                        track["muted"] = value
                        affected = [track["id"]]
                    elif value:  # solo unmutes itself, mutes other audio
                        for t in STATE["tracks"]:
                            if t["kind"] == "audio":
                                t["muted"] = t["id"] != track["id"]
                                affected.append(t["id"])
                    else:
                        for t in STATE["tracks"]:
                            if t["kind"] == "audio":
                                t["muted"] = False
                                affected.append(t["id"])
                return {"action": action, "track_id": track["id"],
                        field: value, "affected_tracks": affected}, None
            if action == "loudness_adjust":
                target_lufs = args.get("target_lufs", -23.0)
                gain = round(target_lufs - STATE["loudness_lufs"], 2)
                if not dry and args.get("clip_id"):
                    _audio_state(args["clip_id"])["volume_db"] = gain
                return {"integrated_lufs": STATE["loudness_lufs"],
                        "target_lufs": target_lufs,
                        "would_apply_db": gain}, None
            if action == "ducking":
                music = _track(args.get("track_id"))
                voice = _track(args.get("voice_track_id"))
                if music is None or voice is None:
                    return None, ("track_id/voice_track_id does not name "
                                  "a track in this sequence; re-list "
                                  "with timeline_get")
                if music["id"] == voice["id"]:
                    return None, ("track_id (music) and voice_track_id "
                                  "must be different tracks")
                if music["kind"] != "audio" or voice["kind"] != "audio":
                    return None, ("ducking needs audio tracks for both "
                                  "track_id (music) and voice_track_id; "
                                  "one of them names a video track (see "
                                  "kind in timeline_get)")
                spans = [(c["frame"], c["frame"] + c["duration"] - 1)
                         for c in STATE["clips"]
                         if c["track_id"] == voice["id"]]
                if not spans:
                    return None, ("voice track has no clips, so there is "
                                  "nothing to duck under")
                amount = args.get("amount_db", -12.0)
                attack = args.get("attack_frames", 6)
                release = args.get("release_frames", 12)
                keys = {0: 0.0}  # one key per frame, last write wins
                for start, end in spans:
                    keys[max(0, start - attack)] = 0.0
                    keys[start] = amount
                    keys[end] = amount
                    keys[end + release] = 0.0
                if not dry:
                    st = _audio_state(music["id"])
                    st["volume_keyframed"] = True
                    st["volume_db"] = None
                return {"track_id": music["id"],
                        "voice_track_id": voice["id"],
                        "amount_db": amount,
                        "voice_spans": len(spans),
                        "keyframes": len(keys)}, None
            if action == "extract_audio":
                if not args.get("clip_id"):
                    return None, "clip_id is required for extract_audio"
                path = args.get("path") or ""
                if not path.lower().endswith((".wav", ".mp3", ".flac")):
                    return None, (f"path must end in .wav, .mp3 or "
                                  f".flac, got {path!r}")
                out = {"clip_id": args["clip_id"], "path": path,
                       "undoable": False}
                if dry:
                    out.update({"would_extract": True,
                                "start_seconds": 0,
                                "duration_seconds": 1})
                else:
                    out.update({"extracted": True, "size_bytes": 0})
                return out, None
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
        if name == "track_edit":
            if action == "add":
                track = {"id": f"track:{uuid.uuid4()}",
                         "kind": args.get("kind") or "video",
                         "name": args.get("name") or "",
                         "muted": False, "hidden": False,
                         "locked": False}
                if not dry:
                    STATE["big_tracks"] = STATE.get("big_tracks", 4) + 1
                    STATE["tracks"].append(track)
                return {"track": track, "kind": track["kind"]}, None
            track = next((t for t in STATE["tracks"]
                          if t["id"] == args.get("track_id")), None)
            if track is None:
                return None, (f"track_id {args.get('track_id')!r} does "
                              f"not name a track in this sequence. Call "
                              f"timeline_get for current track ids and "
                              f"retry")
            if not dry:
                if action == "rename":
                    track["name"] = args.get("name") or ""
                elif action == "set_muted":
                    track["muted"] = bool(args.get("muted"))
                elif action == "set_hidden":
                    track["hidden"] = bool(args.get("hidden"))
                elif action == "set_locked":
                    track["locked"] = bool(args.get("locked"))
                elif action == "remove":
                    STATE["tracks"].remove(track)
            return {"track": dict(track)}, None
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
                if action == "new":
                    STATE["tracks"] = []
                    STATE["audio"] = {}
                    STATE["clips"] = []
                    STATE["subtitles"] = []
                    STATE["subtitle_styles"] = {}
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
                entry = stack.pop()
                if isinstance(entry, dict):
                    _restore(entry["before"] if action == "undo"
                             else entry["after"])
                (STATE["redo"] if action == "undo"
                 else STATE["undo"]).append(entry)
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
            clip_id = f"clip:{uuid.uuid4()}"
            if not dry:
                STATE["clips"].append(
                    {"clip_id": clip_id, "bin_id": args.get("bin_id"),
                     "track_id": args.get("track_id"),
                     "frame": args.get("frame") or 0, "duration": 25})
            return {"clip_id": clip_id,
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


# --- Phase 13 export options (mirror of render_tools.cpp a01) -----------
# The mock implements the same typed export{} mapping/validation as the
# C++ render start so golden 83 and test_export_options.py pin the
# contract without a built binary. Keep in sync with applyExportOptions
# + validateParams; ranges/lists below are copied, not invented.
_EXPORT_PLATFORMS = {
    "youtube": ("1920", "1080", "18", "192k"),
    "youtube-4k": ("3840", "2160", "18", "192k"),
    "reels": ("1080", "1920", "20", "160k"),
    "tiktok": ("1080", "1920", "20", "160k"),
    "shorts": ("1080", "1920", "20", "160k"),
    "square": ("1080", "1080", "20", "160k"),
}
_EXPORT_FORMATS = {
    "mp4": {"f": "mp4", "vcodec": "libx264", "crf": "23",
            "acodec": "aac", "ab": "160k", "movflags": "+faststart"},
    "mkv": {"f": "matroska", "vcodec": "libx264", "crf": "23",
            "acodec": "aac", "ab": "160k"},
    "webm": {"f": "webm", "vcodec": "libvpx-vp9", "crf": "30",
             "acodec": "libopus"},
    "mov": {"f": "mov", "vcodec": "libx264", "crf": "18", "acodec": "aac"},
    "mp3": {"f": "mp3", "acodec": "libmp3lame", "ab": "192k"},
    "wav": {"f": "wav", "acodec": "pcm_s16le"},
}
_PARAM_WHITELIST = {
    "f", "vcodec", "acodec", "crf", "vb", "ab", "aq", "qscale", "g",
    "preset", "movflags", "pix_fmt", "width", "height", "r", "ar", "ac",
    "threads", "qcomp", "bf", "subq", "cmp", "trellis", "properties",
    "vpre", "real_time", "quality", "x265-params",
}
import re as _re
_PARAM_VALUE_SAFE = _re.compile(r"^[A-Za-z0-9_+.:=-]+$")


def _export_params(args):
    """Return (params, label, error_text). Mirrors a01 renderStart order:
    preset/format conflict, format defaults, params overrides, export{}
    overrides, then whitelist validation of the merged params."""
    preset = (args.get("preset") or "").strip() if isinstance(args.get("preset"), str) else ""
    fmt = (args.get("format") or "").strip().lower() if isinstance(args.get("format"), str) else ""
    if preset and fmt:
        return None, None, 'Pass either "preset" or "format" (+ optional "params"), not both.'
    if preset:
        # Mock has no preset repository; a named preset is accepted as a
        # label with no params (real server resolves it or errors).
        params, label = {}, preset
    else:
        chosen = fmt or "mp4"
        if chosen not in _EXPORT_FORMATS:
            return None, None, (f"Unknown \"format\" '{fmt}'. Valid: mp4, mkv, webm, "
                                "mov, mp3, wav")
        params, label = dict(_EXPORT_FORMATS[chosen]), f"format:{chosen}"
    overrides = args.get("params") or {}
    if not isinstance(overrides, dict):
        return None, None, '"params" must be an object of encoder tokens.'
    for key, value in overrides.items():
        if isinstance(value, bool) or not isinstance(value, (str, int, float)):
            return None, None, f'"params.{key}" must be a string or number encoder token.'
        params[key] = value if isinstance(value, str) else (
            str(int(value)) if float(value).is_integer() else repr(value))
    exp = args.get("export")
    if exp is not None:
        if not isinstance(exp, dict):
            return None, None, '"export" must be an object of typed export options.'
        platform = exp.get("platform")
        if platform is not None:
            if not isinstance(platform, str) or platform.strip().lower() not in _EXPORT_PLATFORMS:
                return None, None, (f"Unknown export.platform '{platform}'. Valid: "
                                    "youtube, youtube-4k, reels, tiktok, shorts, square.")
            w, h, crf, ab = _EXPORT_PLATFORMS[platform.strip().lower()]
            params.update(width=w, height=h, crf=crf, ab=ab)
            label += "+" + platform.strip().lower()
        int_fields = [("width", "width", 16, 7680), ("height", "height", 16, 4320),
                      ("crf", "crf", 0, 51), ("sample_rate", "ar", 8000, 192000),
                      ("channels", "ac", 1, 8), ("gop", "g", 1, 1000)]
        for name, key, lo, hi in int_fields:
            if name in exp:
                value = exp[name]
                if isinstance(value, bool) or not isinstance(value, int) or not lo <= value <= hi:
                    return None, None, f"export.{name} must be {lo}..{hi}; got {value!r}."
                params[key] = str(value)
        if "fps" in exp:
            fps = exp["fps"]
            if isinstance(fps, bool) or not isinstance(fps, (int, float)) or not 1 <= fps <= 240:
                return None, None, f"export.fps must be 1..240 (e.g. 25, 29.97, 60); got {fps!r}."
            params["r"] = ("%g" % fps)
        str_fields = [
            ("video_codec", "vcodec", ["libx264", "libx265", "libvpx-vp9",
                                       "libaom-av1", "mpeg4", "prores_ks", "copy"]),
            ("audio_codec", "acodec", ["aac", "libopus", "libmp3lame",
                                       "pcm_s16le", "flac", "copy", "none"]),
            ("encoder_preset", "preset", ["ultrafast", "superfast", "veryfast",
                                          "faster", "fast", "medium", "slow",
                                          "slower", "veryslow"]),
            ("video_bitrate", "vb", []), ("audio_bitrate", "ab", []),
            ("pix_fmt", "pix_fmt", ["yuv420p", "yuv422p", "yuv444p", "nv12"]),
        ]
        for name, key, valid in str_fields:
            if name in exp:
                value = exp[name]
                if not isinstance(value, str) or (valid and value.strip() not in valid):
                    return None, None, (f"export.{name} '{value}' is not supported. "
                                        f"Valid: {', '.join(valid)}.")
                if not _PARAM_VALUE_SAFE.match(value.strip()) or "%" in value:
                    return None, None, f"export.{name} must be a plain encoder token."
                params[key] = value.strip()
        known = {"platform", "width", "height", "fps", "crf", "sample_rate",
                 "channels", "gop", "video_codec", "audio_codec",
                 "encoder_preset", "video_bitrate", "audio_bitrate", "pix_fmt"}
        for key in exp:
            if key not in known:
                return None, None, (f"Unknown export option '{key}'. Valid: "
                                    f"{', '.join(sorted(known))}. Raw encoder tokens "
                                    'go in "params" (whitelisted).')
    for key, value in params.items():
        if key not in _PARAM_WHITELIST:
            return None, None, (f"Refusing render params: parameter '{key}' is not on "
                                "the render whitelist (target=/output redirection and "
                                "arbitrary MLT consumer options are never accepted).")
        if not value or len(value) > 128 or not _PARAM_VALUE_SAFE.match(value) or "%" in value:
            return None, None, (f"Refusing render params: value of '{key}' ('{value}') "
                                "is not a plain encoder token.")
    return params, label, None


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
        if name == "render":
            params, label, error = _export_params(args)
            if error:
                return None, True, error
            if args.get("dry_run"):
                return {"action": "start", "dry_run": True,
                        "output_path": args.get("output_path"),
                        "preset": label, "params": params,
                        "from_frame": args.get("from_frame", 0),
                        "to_frame": args.get("to_frame"),
                        "overwrite": bool(args.get("overwrite"))}, False, None
        job_id = f"job:{uuid.uuid4()}"
        STATE["jobs"][job_id] = {"job_id": job_id, "kind": name,
                                 "state": "running", "progress": 0.5,
                                 "output_path": args.get("output_path")}
        result = {"job_id": job_id, "state": "running",
                  "output_path": args.get("output_path")}
        if name == "render":
            result["preset"] = label
            result["params"] = params
        return result, False, None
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



# --- Fase 14: models tool (mock mirror of models_tools.cpp a06+a11+a12)
# Catalog is deterministic and offline: whisper:tiny (sha256, partial
# download present), seamless (shared HF cache), sam2 tiny
# (unverified), vosk:mock-en (installed, removable). Jobs complete on
# first status poll, like the Phase 6 render/transcribe mock.
MODELS_CATALOG = [
    {"model_id": "whisper:tiny", "feature": "whisper", "name": "tiny",
     "state": "partial", "partial_bytes": 40000, "integrity": "sha256"},
    {"model_id": "whisper:turbo", "feature": "whisper", "name": "turbo",
     "state": "not_installed", "integrity": "sha256"},
    {"model_id": "seamless:seamless-m4t-v2-large", "feature": "seamless",
     "name": "seamless-m4t-v2-large", "state": "not_installed",
     "integrity": "unverified"},
    {"model_id": "sam2:sam2.1_hiera_tiny", "feature": "sam2",
     "name": "sam2.1_hiera_tiny", "state": "not_installed",
     "integrity": "unverified"},
    {"model_id": "vosk:mock-en", "feature": "vosk", "name": "mock-en",
     "state": "installed", "integrity": "unverified"},
]
MODELS_READ_ACTIONS = {"list", "status", "verify"}


def _models_error(code, message, retryable=False):
    return ({"code": code, "hint": message, "retryable": retryable},
            True, message)


def _models_confirm(args, what):
    """confirm_token flow for remove / cache cleanup (destructive)."""
    token = args.get("confirm_token")
    if token in STATE["tokens"] and STATE["tokens"][token] == ("models", what):
        STATE["tokens"].pop(token, None)
        return None
    issued = uuid.uuid4().hex
    STATE["tokens"][issued] = ("models", what)
    return ({"code": "confirmation_required", "confirmation_required": True,
             "confirm_token": issued,
             "summary": f"models {what} is destructive; repeat the call "
                        f"with confirm_token to proceed"},
            True, "confirmation_required: destructive operation; repeat "
                  "with confirm_token from structuredContent")


def handle_models(name, args):
    if name != "models":
        return None
    action = args.get("action")
    catalog = STATE.setdefault("models", [dict(m) for m in MODELS_CATALOG])
    by_id = {m["model_id"]: m for m in catalog}
    read_only_call = action in MODELS_READ_ACTIONS or (
        action == "cache" and (not args.get("cleanup")
                               or args.get("dry_run")))
    if PERMISSIONS == "read-only" and not read_only_call:
        return _models_error(
            "permission_denied",
            "Permission denied: this MCP session is read-only "
            "(MCPLIVE_MCP_PERMISSIONS), so 'models' cannot mutate. "
            "Restart the server with MCPLIVE_MCP_PERMISSIONS=edit.")
    if action == "list":
        feature = args.get("feature")
        models = [m for m in catalog
                  if not feature or m["feature"] == feature]
        return ({"action": "list", "models": models,
                 "python_deps": [{"feature": f, "state": "not_installed"}
                                 for f in ("whisper", "vosk", "seamless",
                                           "sam2")],
                 "cache": _models_cache_summary(catalog)}, False, None)
    if action == "cache":
        cleanup = args.get("cleanup")
        if not cleanup:
            return ({"action": "cache",
                     "cache": _models_cache_summary(catalog)}, False, None)
        if cleanup not in ("partials", "quarantine", "all"):
            return _models_error(
                "invalid_argument",
                f"Unknown cleanup '{cleanup}'. Valid: partials, "
                f"quarantine, all (omit cleanup for a read-only report).")
        if not args.get("dry_run"):
            confirm = _models_confirm(args, "cache cleanup")
            if confirm is not None:
                return confirm
        removed = [{"path": "/mock/cache/whisper/tiny.pt.part",
                    "model_id": "whisper:tiny", "kind": "partial",
                    "size_bytes": 40000, "age_days": 45}]
        if not args.get("dry_run"):
            for m in catalog:
                m.pop("partial_bytes", None)
                if m["state"] == "partial":
                    m["state"] = "not_installed"
        out = {"action": "cache", "cleanup": cleanup,
               "older_than_days": args.get("older_than_days", 30),
               "dry_run": bool(args.get("dry_run")),
               "skipped": [],
               "bytes_freed": 0 if args.get("dry_run") else 40000,
               "cache": _models_cache_summary(catalog)}
        out["would_remove" if args.get("dry_run") else "removed"] = removed
        return out, False, None
    if action == "status":
        job_id = args.get("job_id")
        if job_id:
            job = STATE["jobs"].get(job_id)
            if job is None:
                return _models_error(
                    "stale_id",
                    f"No job '{job_id}'. Call models list or jobs list "
                    f"for current ids.")
            if job["state"] == "running":
                job["state"] = "done"
                job["progress"] = 1.0
            return {"action": "status", "job": dict(job)}, False, None
        entry = by_id.get(args.get("model_id", ""))
        if entry is None:
            return _models_error(
                "invalid_argument",
                "models status needs model_id from models list "
                "(e.g. \"whisper:turbo\") or job_id.")
        return {"action": "status", "model": dict(entry)}, False, None
    if action in ("download", "verify", "remove"):
        entry = by_id.get(args.get("model_id", ""))
        if entry is None and action == "download" and \
                str(args.get("model_id", "")).startswith("vosk:"):
            return _models_error(
                "unsupported",
                "Vosk models have no automatic catalog. Download an "
                "archive from alphacephei.com/vosk/models and add it "
                "in Settings > Plugins > Speech to text.")
        if entry is None:
            return _models_error(
                "invalid_argument",
                f"Unknown model_id '{args.get('model_id')}'. Call models "
                f"list for catalog ids (model_id is a catalog key, not "
                f"a URL or path).")
        if action == "download":
            if entry["feature"] == "vosk":
                return _models_error(
                    "unsupported",
                    "Vosk models have no automatic catalog. Download an "
                    "archive from alphacephei.com/vosk/models and add it "
                    "in Settings > Plugins > Speech to text.")
            if entry["state"] == "installed":
                return ({"action": "download", "already_installed": True,
                         "model": dict(entry)}, False, None)
            job_id = f"job:{uuid.uuid4()}"
            STATE["jobs"][job_id] = {
                "job_id": job_id, "kind": "model-download",
                "state": "running", "progress": 0.5,
                "detail": {"model_id": entry["model_id"]}}
            return ({"action": "download", "job_id": job_id,
                     "model_id": entry["model_id"],
                     "hint": "Poll models status {job_id}; cancel keeps "
                             "the .part file and retrying resumes."},
                    False, None)
        if action == "verify":
            if entry["state"] != "installed":
                return ({"action": "verify", "model": dict(entry),
                         "integrity": "unverified",
                         "hint": "Model is not installed; download "
                                 "it first."}, False, None)
            job_id = f"job:{uuid.uuid4()}"
            STATE["jobs"][job_id] = {
                "job_id": job_id, "kind": "model-verify",
                "state": "running", "progress": 0.5,
                "detail": {"model_id": entry["model_id"]}}
            return ({"action": "verify", "job_id": job_id,
                     "model_id": entry["model_id"]}, False, None)
        # remove: confirm-first (production permission layer asks
        # before the handler ever sees the call)
        confirm = _models_confirm(args, f"remove {entry['model_id']}")
        if confirm is not None:
            return confirm
        if entry["state"] != "installed":
            return _models_error(
                "not_installed",
                f"Model {entry['model_id']} is not installed; nothing "
                f"to remove.")
        if entry["feature"] == "seamless":
            return _models_error(
                "unsupported",
                "Seamless lives in the shared Hugging Face cache; "
                "remove it manually.")
        entry["state"] = "not_installed"
        return ({"action": "remove", "model_id": entry["model_id"],
                 "bytes_freed": 12345}, False, None)
    if action == "install_deps":
        feature = args.get("feature", "")
        if feature not in ("whisper", "vosk", "seamless", "sam2"):
            return _models_error(
                "invalid_argument",
                f"Unknown feature '{feature}'. Valid features: whisper, "
                f"vosk, seamless, sam2.")
        job_id = f"job:{uuid.uuid4()}"
        STATE["jobs"][job_id] = {"job_id": job_id, "kind": "python-deps",
                                 "state": "running", "progress": 0.5,
                                 "detail": {"feature": feature}}
        return ({"action": "install_deps", "job_id": job_id,
                 "feature": feature}, False, None)
    if action == "cancel":
        job = STATE["jobs"].get(args.get("job_id", ""))
        if job is None or job["state"] != "running":
            return _models_error(
                "not_cancellable",
                "models cancel needs a running job_id from models "
                "download/install_deps.")
        job["state"] = "cancelled"
        return ({"action": "cancel", "job_id": job["job_id"],
                 "hint": f"Cancelled job {job['job_id']}; partial "
                         ".part data is kept and retrying the "
                         "download resumes."}, False, None)
    return _models_error(
        "invalid_argument",
        f"Unknown models action '{action}'. Valid: list, status, "
        f"download, install_deps, cancel, remove, verify, cache.")


def _models_cache_summary(catalog):
    partial = sum(m.get("partial_bytes", 0) for m in catalog)
    return {"folders": [{"path": "/mock/cache/whisper",
                         "feature": "whisper", "free_bytes": 10**11}],
            "installed_bytes": 12345, "partial_bytes": partial,
            "partial_count": 1 if partial else 0,
            "stale_partial_bytes": partial,
            "quarantine_bytes": 0, "quarantine_count": 0}
# --- Phase 15 (appended): ai_* mock handler -------------------------------
# No AI backend/model is installed in the mock, on purpose: backends
# reports available:false with a teaching detail, start/download fail
# with code "no_backend", dry_run still returns a plan, and cloud
# without allow_cloud:true is refused before anything runs. This
# mirrors the transcribe honest-gate shape (backends entries are
# {backend, available, detail}); the success path (real job/result)
# needs a real backend fixture and is deliberately not faked here.
AI_JOB_TOOLS = ("ai_translate", "ai_voice", "ai_matting", "ai_upscale",
                "ai_stabilize", "ai_detect", "ai_silence", "ai_separate",
                "ai_denoise", "ai_colorize", "ai_interpolate",
                "ai_generate", "ai_search")
AI_TOOLS = ("ai_models",) + AI_JOB_TOOLS
# Tools whose start needs a media source (exactly one of bin_id /
# clip_id / path, like transcribe's bin_id|path rule).
AI_SOURCE_TOOLS = ("ai_matting", "ai_upscale",
                   "ai_stabilize", "ai_detect", "ai_silence",
                   "ai_separate", "ai_denoise", "ai_colorize",
                   "ai_interpolate")
AI_CATALOG = [{"id": f"{tool}-local", "tool": tool, "available": False,
               "license": "unknown (mock catalog; verify before "
                          "download)",
               "size_bytes": None,
               "hardware_minimum": "unknown (mock catalog)",
               "detail": "catalog placeholder; no model installed"}
              for tool in AI_JOB_TOOLS]


def _ai_backends(tool):
    return [
        {"backend": "local", "available": False,
         "detail": f"no local backend/model installed for {tool}; "
                   f"install one with ai_models action \"download\" "
                   f"(see ai_models action \"list\")"},
        {"backend": "cloud", "available": False,
         "detail": "cloud backend; requires explicit opt-in "
                   "allow_cloud:true and a cost warning before use"},
    ]


def _ai_coded(code, message, extra=None):
    structured = {"code": code}
    structured.update(extra or {})
    return structured, True, message


def _ai_validation_problem(name, args):
    """Conditional requirements schema validation cannot express
    (they only apply to action start). Returns a teaching message
    naming the offending argument, or None."""
    sources = [key for key in ("bin_id", "clip_id", "path")
               if args.get(key)]
    if len(sources) > 1:
        return (f"{name} start: pass only one of \"bin_id\", "
                f"\"clip_id\" or \"path\", not both/multiple "
                f"({', '.join(sources)}); drop the extras and retry")
    if name in AI_SOURCE_TOOLS and not sources:
        return (f"{name} start needs a source: \"bin_id\" "
                f"(bin:<uuid> from bin_list), \"clip_id\" "
                f"(clip:<uuid> from timeline_get) or \"path\" "
                f"(media file inside the allowed roots)")
    if name == "ai_translate" and args.get("text") and \
            args.get("segments"):
        return ('Pass either "segments" or "text" for ai_translate '
                'start, not both; omit both to translate an existing '
                'subtitle layer (source_layer).')
    if name == "ai_translate" and not args.get("target_language"):
        return ('ai_translate start needs "target_language" '
                '(e.g. "en", "pt-BR"); pass it and retry')
    if name == "ai_voice" and not args.get("text"):
        return ('ai_voice start needs "text" to speak; pass the '
                'text and retry')
    if name == "ai_generate" and not args.get("prompt"):
        return ('ai_generate start needs "prompt" describing the '
                'image/video to generate; pass it and retry')
    if name == "ai_search" and not args.get("query"):
        return ('ai_search start needs "query" (semantic search '
                'text); pass it and retry')
    return None


def handle_ai(name, args):
    """Phase 15 dispatch; None means not an ai_* call. Order:
    read-only permission, conditional validation (teaches the
    argument), cloud opt-in, dry_run plan, honest no_backend."""
    if name not in AI_TOOLS:
        return None
    action = args.get("action")
    if name == "ai_search":
        backend = args.get("backend")
        if backend == "cloud" and not args.get("allow_cloud"):
            return _ai_coded(
                "cloud_opt_in_required",
                "cloud backend refused: pass allow_cloud:true "
                "to opt in")
        if action == "backends":
            return ({"action": "backends",
                     "cloud_requires_opt_in": True,
                     "backends": [{"id": "local",
                                   "backend": "local",
                                   "available": False,
                                   "detail": "mock: no embedder"}]},
                    False, None)
        if action == "query":
            if not args.get("text"):
                return _ai_coded(
                    "invalid_argument",
                    'ai_search query needs "text"')
            return _ai_coded(
                "no_backend",
                "no local embedding backend available",
                {"backends": [{"backend": "local",
                               "available": False}]})
        if action == "index":
            if args.get("dry_run"):
                return ({"action": "index", "dry_run": True,
                         "plan": {"tool": "ai_search",
                                  "action": "index",
                                  "backend": backend or "local",
                                  "backend_available": False}},
                        False, None)
            return _ai_coded(
                "no_backend",
                "no local embedding backend available",
                {"backends": [{"backend": "local",
                               "available": False}]})
        if action == "status":
            if args.get("job_id"):
                return _ai_coded(
                    "not_found",
                    "No ai_search index job in this session")
            return ({"action": "status", "indexed_clips": 0,
                     "indexed_frames": 0, "clips": [],
                     "active_jobs": 0}, False, None)
        if action == "cancel":
            return _ai_coded(
                "invalid_argument",
                'ai_search cancel needs "job_id"')
    if name == "ai_separate" and action == "start":
        for stem in args.get("stems") or []:
            if stem not in ("vocals", "drums", "bass", "other",
                            "piano", "guitar", "instrumental"):
                return _ai_coded(
                    "invalid_argument",
                    f'Unknown stem "{stem}". Valid stems: '
                    "vocals, drums, bass, other")
    if action == "backends":
        return ({"action": "backends", "tool": name,
                 "backends": _ai_backends(name),
                 "cloud_requires_opt_in": True}, False, None)
    if name == "ai_models" and action in ("catalog", "list"):
        models = [{"id": "whisper-cpp-tiny", "license": "MIT",
                   "installed": False, "location": "local"},
                  {"id": "argos-translate", "license": "MIT",
                   "installed": False, "location": "local"},
                  {"id": "openai-whisper-api",
                   "license": "proprietary service",
                   "installed": False, "location": "cloud"}]
        if action == "list":
            models = [m for m in models if m["installed"]]
        return ({"action": action, "models": models,
                 "cloud_requires_opt_in": True}, False, None)
    if action in ("status", "result", "cancel"):
        job_id = args.get("job_id")
        if not job_id:
            return _ai_coded(
                "invalid_argument",
                f'{name} action "{action}" needs "job_id" (the '
                f'job:<uuid> returned by {name} action "start"); '
                f'pass job_id and retry')
        job = STATE["jobs"].get(job_id)
        if job is None or job.get("kind") != name:
            return _ai_coded(
                "stale_id",
                f"unknown job_id {job_id!r} for {name}; jobs are "
                f"in-memory per session -- list them with jobs "
                f'action "list" or start a new one with {name} '
                f'action "start"')
        return dict(job), False, None
    # start / download from here.
    if PERMISSIONS == "read-only":
        return _ai_coded(
            "permission_denied",
            f"permission denied: server is in read-only mode "
            f"(MCPLIVE_MCP_PERMISSIONS=read-only); '{name}' "
            f"action '{action}' is a write/job operation")
    if name == "ai_models":  # download
        model = args.get("model_id")
        if not model:
            return _ai_coded(
                "invalid_argument",
                'ai_models action "download" needs "model_id" (an id '
                'from ai_models action "catalog"); pass model_id '
                'and retry')
        if model not in ("whisper-cpp-tiny", "argos-translate",
                         "openai-whisper-api"):
            return _ai_coded(
                "invalid_argument",
                f"No AI model with id {model!r} in the catalog. "
                f'Call ai_models action "catalog" and retry')
        if model == "openai-whisper-api" and \
                not args.get("allow_cloud"):
            return _ai_coded(
                "cloud_opt_in_required",
                "cloud service, not a downloadable model; repeat "
                "with allow_cloud=true to opt in explicitly")
        if args.get("dry_run"):
            return ({"action": "download", "dry_run": True,
                     "plan": {"tool": "ai_models",
                              "model_id": model},
                     "cloud_requires_opt_in": True}, False, None)
        return _ai_coded(
            "download_unavailable",
            f"No verified direct download URL for {model!r} yet, "
            "so nothing was downloaded; install it manually")
    else:
        problem = _ai_validation_problem(name, args)
        if problem:
            return _ai_coded("invalid_argument", problem)
    backend = args.get("backend") or "local"
    if backend.startswith("cloud") and not args.get("allow_cloud"):
        return _ai_coded(
            "cloud_opt_in_required",
            f"cloud backend for {name} refused: cloud use is "
            f"opt-in only and may cost money; pass "
            f"allow_cloud:true to opt in explicitly (cost is "
            f"warned before anything runs), or use a local backend",
            {"backends": _ai_backends(name)})
    # Any named local backend is accepted by the mock; production
    # validates against its real backend enum (schema).
    plan = {"tool": name, "action": action, "backend": backend,
            "model": args.get("model"),
            "source": {key: args[key] for key in
                       ("bin_id", "clip_id", "path", "prompt",
                        "query", "text") if args.get(key)}}
    if args.get("dry_run"):
        return ({"action": action, "dry_run": True, "plan": plan,
                 "cloud_requires_opt_in": True}, False, None)
    return _ai_coded(
        "no_backend",
        f"no_backend: no {'download source/backend' if name == 'ai_models' else 'local backend/model'} "
        f"is installed/configured for {name}, so nothing was "
        f"{'downloaded' if name == 'ai_models' else 'run'}. "
        f"Install a model with ai_models action \"download\" "
        f"(catalog: ai_models action \"list\"), or opt in to "
        f"cloud with backend \"cloud\" + allow_cloud:true. "
        f"Call {name} action \"backends\" to see what was "
        f"detected.",
        {"backends": _ai_backends(name)})


def handle_agentic(name, args):
    """Phase 19 agentic glue; None means not an agentic call."""
    if name != "agentic":
        return None
    agentic = STATE["agentic"]
    action = args.get("action")

    def status():
        trail = agentic["trail"]
        return {"action": action, "enabled": agentic["enabled"],
                "paused": agentic["enabled"] and agentic["paused"],
                "speed": agentic["speed"],
                "current_step": trail[-1] if trail else None,
                "next_step": None, "event_count": len(trail)}

    if action == "status":
        return status(), False, None
    if action == "enable":
        speed = (args.get("speed") or agentic["speed"]).lower()
        speed = {"real-time": "realtime", "real_time": "realtime",
                 "accelerated": "fast"}.get(speed, speed)
        if speed not in ("realtime", "fast", "instant"):
            return ({"code": "invalid_argument"}, True,
                    f'Unknown agentic speed "{speed}". Valid speed '
                    'values: "realtime", "fast", "instant".')
        agentic["enabled"] = True
        agentic["speed"] = speed
        return status(), False, None
    if action == "disable":
        agentic["enabled"] = False
        agentic["paused"] = False
        return status(), False, None
    if action in ("pause", "resume"):
        if not agentic["enabled"]:
            return ({"code": "agentic_disabled"}, True,
                    "Agentic mode is disabled, so it cannot be "
                    f"{action}d. Call agentic action \"enable\" first.")
        agentic["paused"] = action == "pause"
        return status(), False, None
    if action == "events":
        limit = max(1, int(args.get("limit") or 50))
        events = agentic["trail"][-limit:]
        return ({"action": "events", "enabled": agentic["enabled"],
                 "paused": agentic["enabled"] and agentic["paused"],
                 "count": len(events), "events": events}, False, None)
    return ({"code": "invalid_argument"}, True,
            f"Unknown agentic action {action!r}.")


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
        agentic_result = handle_agentic(name, args)
        if agentic_result is not None:
            structured, is_error, error_text = agentic_result
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text)
        models = handle_models(name, args)
        if models is not None:
            structured, is_error, error_text = models
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text)
        ai = handle_ai(name, args)
        if ai is not None:
            structured, is_error, error_text = ai
            return tool_result(request_id, structured, modern=modern,
                               is_error=is_error, error_text=error_text)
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
                               {"entries": [e.get("label", e) if isinstance(e, dict) else e
                                            for e in STATE["undo"]],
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
                   "tracks": STATE.get("tracks", [])}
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
