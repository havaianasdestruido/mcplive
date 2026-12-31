<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCP Phase 6 — render, jobs, tasks, interchange, transcription

## Tools

- `render` — `presets` (catalog; preset data is untrusted, output
  redirect fields are validated), `start` (preset id + `output_path`
  inside allowed write roots, `overwrite:false` by default, immutable
  project snapshot for the job, returns `job_id`), `status`, `list`,
  `cancel`. Rendering runs out of process and never blocks editing.
- Phase 13 export parity: `start` also takes typed `export{}`
  (platform youtube/youtube-4k/reels/tiktok/shorts/square, width/height/
  fps, codecs, crf/bitrates, sample_rate/channels, encoder_preset, gop,
  pix_fmt) overriding preset/format, plus `from_frame`/`to_frame` range
  and `dry_run` plan. Full table/examples: `export.md`; GUI x MCP
  ffprobe acceptance: `tests/mcp/acceptance_export.py`.
- `render_presets` — preset catalog list/get (read-only).
- `jobs` — generic registry: `list`, `status`, `cancel` with
  `state` (`queued|running|done|failed|cancelled`) and `progress`.
  Render, proxy, analysis and transcription jobs all appear here.
- `render_validate` — post-render validation of a file: streams,
  duration, resolution (`valid`, `streams`, `duration_frames`).
  "Rendered" without validation is not a result.
- `interchange` — `export_otio` / `import_otio` (OpenTimelineIO).
  Import supports `dry_run` plan first; paths validated against
  allowed roots; imported project data is untrusted input.
- `transcribe` — `start` (bin_id/path) as a job, `status`, `cancel`.
  If no speech backend is available the error names what is missing
  instead of pretending; `subtitles from_transcription` and
  `media_analyze transcription` point here.

## Tasks (modern era)

Modern clients (2026-07-28) see the `tasks` capability in
`server/discover` and can `tasks/list`, `tasks/get`, `tasks/cancel`
long-running work (render/transcribe) with progress notifications.
Legacy clients use the `jobs` tool for the same registry.

## Testing

Golden 53–60 (`tests/mcp/golden/`) pin the protocol shape against
the mock (60/60) and the real flow against the binary. The harness
has no poll/until step, so render status is checked once with a
flexible state; the real acceptance polls until `done` and then
validates the output file.
