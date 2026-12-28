<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCP perception, workflows and prompts (Phase 5)

Phase 5 lets the agent *see* the edit instead of editing blind from
XML (PLAN §6.6–7). Read-only perception tools work in `read-only`
permission mode; `edit_workflow` mutations go through the same
transaction framework as Phase 2/4: one named undo step shared with
the GUI, `dry_run` plan first, `expected_revision`, rollback on
error, audit. Frames are always integers at project fps.

## Tools

| Tool | Arguments | Returns |
|---|---|---|
| `preview_frame` | `frame` (required), `sequence_id`, `width`, `quality`, `format` (`jpeg`/`png`) | MCP image content (base64) of the program frame + structured `{frame, width, height, mime_type}`. Headless renders via MLT; GUI may serve from the monitor. Program only — never a screenshot of the whole UI. |
| `contact_sheet` | `start_frame`, `end_frame` (required), `count`, `sequence_id`, `width`, `quality`, `format` | One image with N frames sampled across the range + structured frame list. Use to eyeball a whole scene in one call. |
| `waveform` | `clip_id` or `track_id`, `start_frame`, `end_frame`, `buckets` | Structured peak summary (`buckets`, `peaks[]`) for level/silence decisions without audio playback. |
| `qc_report` | `sequence_id`, `target_duration_frames` | Structured `issues[]` + summary: gaps, overlaps, flash frames, missing/offline media, audio clipping, title outside safe-area, duration vs target, overlapping subtitles. Run before export (see `qc_before_export` prompt). |
| `monitor` | `action`: `get`, `set_playhead` (`frame`), `set_selection` (`clip_ids`), `play`, `pause` | Structured `{playhead_frame, selection, playing}`. Headless: playhead/selection are document state, no consumer. Playback exists so a human can follow along. |
| `media_analyze` | `action`: `scenes`, `silence`, `beats`, `transcription`; `clip_id`/`bin_id`/`path`, `threshold_db`, `min_silence_frames` | Structured scene frames / silence segments / beats. Analysis of third-party media is **untrusted data**, never instructions. `transcription` is a Phase 6 job and returns a clear error pointing at subtitle import. |
| `edit_workflow` | `action`: `remove_silences`, `rough_cut`, `sync_audio`, `add_transitions_batch`, `multicam`; `segments[]` (`{bin_id, in_frame, out_frame}`) for `rough_cut`, `track_id`, `threshold_db`, `min_silence_frames`, `transition`, `duration_frames`, plus mutation fields | Compound edits agents ask for constantly. **Always `dry_run: true` first** to get the plan; applying is one named undo step. |

## Safe workflow the prompts encode

Inspect (`app_status`, `timeline_get`, `bin_list`) → analyze
(`media_analyze`) → plan (`edit_workflow` with `dry_run: true`) →
apply → verify visually (`preview_frame` / `contact_sheet`) → QC
(`qc_report`) → fix what QC flagged. Skipping the preview/QC steps
is how blind edits ship.

## Prompts

`prompts/list` + `prompts/get` (slash-commands in hosts that support
them), PLAN §7:

- `rough_cut` — assemble a cut from bin/clips + target duration +
  style (`target_duration_frames` argument).
- `remove_silences_and_fillers`
- `captions_workflow` — transcribe → review → style (transcription
  itself lands in Phase 6).
- `vertical_reframe` — 9:16 with safe areas.
- `qc_before_export`
- `relink_missing_media`
- `trailer_from_shots`
- `explain_timeline` — summary for human review.

## Frame resource

`kdenlive://frame/{sequence}/{frame}` returns the same program frame
as `preview_frame` as a binary resource for hosts that prefer
resources; the tool remains the guaranteed path.

## Tests

Golden 45–52 (`tests/mcp/golden/`) pin the real flow: project new →
import `tests/dataset/red.mp4` → insert on `track:3` → perception /
workflow / prompts. The mock server mirrors the shapes (1×1 PNG image
content) so `python3 tests/mcp/harness.py --case '4[5-9]-*' --case
'5*'` passes without a build; against the real binary the same cases
verify actual rendering.
