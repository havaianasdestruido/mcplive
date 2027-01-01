<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCP protocol harness (Phase 0-5)

Golden-case tests for the mcplive MCP stdio server. Python 3 standard
library only — no pip, no build needed for the self-test.

## What it checks

`harness.py` launches any MCP stdio server command, speaks
newline-delimited JSON-RPC 2.0, and replays the versioned cases in
`golden/*.json` (in filename order, one server process, unless a case
sets `"restart": true` for a fresh connection):

| Case | Pins |
|---|---|
| `01-initialize-legacy` | legacy handshake, `serverInfo.name == "mcplive"`, tools capability |
| `02-notifications-initialized` | notification produces **no** response |
| `03-tools-list-legacy` | `app_status` present with input/output schema + annotations |
| `04-tools-call-app-status` | `content` + `structuredContent` + `isError: false` |
| `05-ping-legacy` | legacy `ping` → empty result |
| `06-method-not-found` | unknown method → `-32601` |
| `07-invalid-json` | non-JSON line → `-32700`, `id: null`, server survives |
| `08-invalid-request` | missing `method` → `-32600` |
| `09-server-discover-modern` | 2026-07-28 `_meta`, `resultType: "complete"` (fresh connection) |
| `10-tools-list-modern` | modern `tools/list` carries `resultType` |
| `11-resources-list-legacy` | fresh legacy conn.; resources capability + frozen URIs |
| `12-resources-read-project-info` | read without project succeeds, `contents[]` shape |
| `13-resources-read-unknown-legacy` | unknown uri → `-32002` (legacy code) |
| `14-resources-templates-list-empty` | templates method exists, empty array |
| `15-prompts-list-empty` | prompts/list has the Phase 5 workflow prompts |
| `16-completion-complete-empty` | completion values `[]`, total 0 (both ref kinds) |
| `17-logging-set-level` | legacy `logging/setLevel` accepted |
| `18-tools-list-cursor` | cursor past end → empty page; garbage cursor → `-32602` |
| `19-tools-call-read-no-project` | read tool, no project → `isError` naming project |
| `20-tools-call-invalid-args` | enum + unknown-arg validation → `isError` naming argument |
| `21-notifications-cancelled` | cancelled notification unanswered, server alive |
| `22-resources-modern` | modern list `resultType`/`ttlMs`/`cacheScope`; unknown uri → `-32602` |
| `23-write-dry-run` | `dry_run:true` plans without mutating, returns revision |
| `24-write-expected-revision` | stale `expected_revision` → `revision_conflict` isError |
| `25-write-read-only-permission` | `MCPLIVE_MCP_PERMISSIONS=read-only` (case `env`) denies writes |
| `26-write-confirm-token` | destructive close: `confirmation_required` + token, captured and spent |
| `27-write-undo-redo` | edit → `history undo` → `history redo`, revision each time |
| `28-write-batch-atomic-failure` | invalid batch op → isError, nothing applied |
| `29-tools-list-write` | Phase 2 write tools listed |
| `30-write-stale-id` | unknown clip id → `stale_id` isError, re-list hint |
| `31-app-status-mode-revision` | `app_status` mode/clients/revision + subscribe capability |
| `32-subscriptions-legacy` | subscribe → mutation → `notifications/resources/updated`; unsubscribe stops it |
| `33-subscriptions-listen-modern` | modern `subscriptions/listen` (`{uris:[...]}`) → updated notification |
| `34-elicitation-fallback` | no elicitation capability → Phase 2 confirm_token flow |
| `35-elicitation-accept` | elicitation capability → server `elicitation/create`, accept proceeds |
| `36-revision-race` | same `expected_revision` twice: first wins, second `revision_conflict` |
| `37-effect-keyframe-undo` | effect add (`effect:<uuid>`) + keyframes set/list + undo |
| `88-keyframes-stability` | onda 6 a15 (a04/a09/a12): string-value range bypass, strict frames/value, easing round-trip, list pagination, move/remove guards, rect validation, audiopan raw range |
| `38-transition-composition` | crossfade + composition add/update (`composition:<uuid>`) |
| `39-title-create-update` | editable lower-third title create/update |
| `87-title-edit-stability` | onda 6 a15 (a03/a10): XML-invalid chars, strict types, ignored-field errors, name cap, duration-only update, no-op changed:false, subtitle clear, unicode round-trip |
| `40-subtitles-add-list-export` | subtitle frames add/list, SRT export, transcription gate (Phase 6) |
| `86-subtitles-stability` | onda 6 a15 (a02/a10): duplicate-start, strict frames, ASS injection via style/font name, control chars, update dry_run validation/preview, style strictness, import dry_run SRT/SBV estimate, export-overwrite + remove confirm_token |
| `41-audio-volume-loudness` | volume dB, loudness measure + dry-run adjust, fade |
| `85-audio-edit-stability` | onda 6 a15 (a01/a08): strict types, get/loudness expected_revision, fade resize undo/redo, solo unmutes, ducking video-track + frame-0 dedupe, replaced/pan_keyframed, extract dry_run w/o token |
| `42-invalid-parameter-teaches-range` | out-of-range/wrong-type/unknown effect refused teaching range/default |
| `43-relink-proxy` | relink all missing from folder, proxy status/enable |
| `44-tools-list-phase4` | Phase 4 tools listed |
| `45-preview-frame` | preview_frame returns non-empty base64 image content |
| `46-contact-sheet` | contact_sheet range image |
| `47-waveform` | waveform peak buckets for a clip |
| `48-qc-report` | qc_report issues array |
| `49-monitor-playhead` | monitor get/set_playhead round-trip |
| `50-media-analyze` | silence/scenes segments; transcription gated Phase 6 |
| `51-edit-workflow-rough-cut` | rough_cut dry_run plan, apply, one undo |
| `52-prompts-rough-cut` | prompts/list + prompts/get rough_cut (dry_run workflow) |
| `53-render-start-status` | render presets + start short + status (no poll in harness: flexible state) |
| `54-render-cancel` | render start + cancel + status |
| `55-jobs-list-status` | jobs list/status for a render job |
| `56-interchange-export-otio` | interchange export_otio to /tmp |
| `57-interchange-import-otio` | interchange import_otio dry_run plan |
| `58-tasks-modern` | modern discover tasks capability + tasks/list |
| `59-transcribe-gate` | transcribe start (job or honest backend gate) |
| `60-render-validate` | render_validate on dataset file |
| `69-export-options` | Phase 13 export{} invalid platform teaches |
| `83-export-matrix` | Phase 13 a15 platform/typed export dry_run params + teaching errors (mock + real) |
| `69-models-list-cache` | Fase 14: `models` listed; list states incl. `partial` + `python_deps` + cache summary; cache report/dry-run read-only |
| `70-models-download-job` | Fase 14: download/install_deps jobs, cancel keeps `.part`, coded teaching errors (`code`/`hint`/`retryable`) |
| `71-models-remove-cache-confirm` | Fase 14: remove + cache cleanup behind `confirm_token`; nothing mutates before confirm |
| `72-models-read-only` | Fase 14: read-only session lists/reports but download/remove/cleanup are `permission_denied` |
| `69-tools-list-phase15` | Phase 15 ai_* tools listed across both pages (50/page, `$capture:cursor`) |
| `70-ai-models` | ai_models list/backends; download teaches, dry_run plan, cloud w/o opt-in refused, no_backend honest |
| `71-ai-translate` | ai_translate backends/validation/dry_run/cloud-refused/no_backend |
| `72-ai-voice` | ai_voice backends/validation/dry_run/cloud-refused/no_backend |
| `73-ai-matting` | ai_matting backends/validation/dry_run/cloud-refused/no_backend |
| `74-ai-upscale` | ai_upscale backends/validation/dry_run/cloud-refused/no_backend |
| `75-ai-stabilize` | ai_stabilize backends/validation/dry_run/cloud-refused/no_backend |
| `76-ai-detect` | ai_detect backends/validation/dry_run/cloud-refused/no_backend |
| `77-ai-silence` | ai_silence backends/validation/dry_run/cloud-refused/no_backend |
| `78-ai-separate` | ai_separate backends/validation/dry_run/cloud-refused/no_backend |
| `79-ai-denoise` | ai_denoise backends/validation/dry_run/cloud-refused/no_backend |
| `80-ai-colorize` | ai_colorize backends/validation/dry_run/cloud-refused/no_backend |
| `81-ai-interpolate` | ai_interpolate backends/validation/dry_run/cloud-refused/no_backend |
| `82-ai-generate` | ai_generate backends/validation/dry_run/cloud-refused/no_backend |
| `83-ai-search` | ai_search backends/validation/dry_run/cloud-refused/no_backend |
| `84-ai-permissions-validation` | read-only denies ai start, allows backends; unknown arg / invalid action teach |

On top of the golden expectations, every run enforces:

- **Stdout purity** — every stdout line must be a valid JSON-RPC 2.0
  message. One stray log line (qDebug, MLT warning) fails the run.
  Stderr is captured separately and shown on failure.
- **Id echo** — each response carries the exact id of its request.
- **Exit on EOF** — closing stdin must end the server
  (`--no-exit-check` to waive).

Golden matching is by **subset**: dicts match key-by-key (extra actual
keys ignored), lists use contains-semantics (extra actual elements
ignored, so new tools don't break old cases), scalars are exact, and
`"$any"` / `"$nonempty_string"` / `"$type:<t>"` are wildcards.
`"$empty_array"` / `"$empty_object"` pin exact emptiness (a plain
`[]`/`{}` would subset-match anything) and `"$contains:<text>"`
(case-insensitive) pins that an actionable error message names the
offending argument/project without freezing its wording. Cases
pin the contract, not incidental fields. Where the 2026-07-28 spec
details still need checking against the dated schema (exact
`server/discover` fields, `ttlMs`/`cacheScope`), the cases deliberately
under-pin and say so in their `description`.

## Run it

Self-test against the bundled mock (no C++ binary needed):

```sh
python3 tests/mcp/harness.py            # defaults to mock_server.py
python3 tests/mcp/selftest.py           # + negative tests (pollution, bad id)
python3 tests/mcp/test_export_options.py  # Phase 13 export{} matrix vs mock (43 cases)
```

Against the real server (cases 19–20 assume it was launched
with **no project argument**, so read tools hit the no-project path):

```sh
python3 tests/mcp/harness.py -- ./build/bin/kdenlive --mcp
# headless without a display:
QT_QPA_PLATFORM=offscreen python3 tests/mcp/harness.py -- ./build/bin/kdenlive --mcp
# or via environment, e.g. in CI:
MCP_SERVER_CMD="./build/bin/kdenlive --mcp" python3 tests/mcp/harness.py
```

Useful flags: `--case '09-*'` (subset), `-v` (echo traffic),
`--timeout 10`, `--env KEY=VAL` (repeatable, for the server),
`--cwd DIR`, `--report-json report.json` (machine-readable result).
Exit code: `0` all pass, `1` failures, `2` usage/no cases.

## MCP Inspector

The Inspector is a *client*, so the harness doesn't run "against" it —
both point at the same server command. Use the Inspector to explore
interactively what the harness checks automatically:

```sh
npx @modelcontextprotocol/inspector ./build/bin/kdenlive --mcp
# headless CLI mode, e.g. listing tools:
npx @modelcontextprotocol/inspector --cli ./build/bin/kdenlive --mcp --method tools/list
```

(Check `npx @modelcontextprotocol/inspector --help` for the exact
flags of the installed version; the Inspector is not vendored here.)

## Files

- `harness.py` — the runner (stdlib only).
- `mock_server.py` — minimal reference implementation of the Phase 0+1+2+3
  contract (read stubs, stateful write tools with dry_run/revision/
  confirm_token/undo/batch semantics, resources, pagination,
  subscriptions with updated notifications, elicitation/create
  round-trip with confirm_token fallback), for
  self-testing before/without the C++ server. Supports
  `--pollute` / `--bad-id` negative-test modes. Not the product.
- `selftest.py` — harness vs. mock, positive and negative.
- `golden/*.json` — versioned cases: `send` (or `send_raw`) +
  `expect` (subset) or `expect_none`, optional `restart`, `timeout`,
  per-case `env` (implies restart), and step `capture`
  (`{"token": "result.structuredContent.confirm_token"}`) spent later
  as `"$capture:token"` in a send payload. Phase 3 steps without
  `send`: `expect_notification` (wait for a server notification,
  order vs. the tool response unpinned) and `expect_server_request`
  + `respond` (answer a server->client request such as
  `elicitation/create` with its id).

## Adding a case

Drop a new `NN-name.json` in `golden/`. Keep expectations subset-minimal:
pin codes, names and shapes the contract guarantees; use wildcards for
versions, free text and provider-defined payloads. If a case needs a
fresh connection (different protocol era, fresh document), set
`"restart": true`.

## Phase 15 ai_* contract (golden 69-84, appended)

The 14 Phase 15 tools (`ai_models`, `ai_translate`, `ai_voice`,
`ai_matting`, `ai_upscale`, `ai_stabilize`, `ai_detect`, `ai_silence`,
`ai_separate`, `ai_denoise`, `ai_colorize`, `ai_interpolate`,
`ai_generate`, `ai_search`) each have their own production schema --
discover it via `tools/list`, there is no single generic field set
(`ai_models` is `catalog|list|status|download|remove`, catalog vs
installed-only list; `ai_search` is `backends|index|status|query|cancel`
with `text`/`top_k`, and status without `job_id` is the index-cache
summary). What is uniform, and what golden 69-84 pin:

- `backends` (or `ai_models catalog`/`list`) reports entries as
  `{backend, available, detail}` plus `cloud_requires_opt_in: true`
  (local first);
- conditional requirements (`target_language`, `text`, `prompt`, a
  media source, ...) are taught by the handler naming the argument,
  not schema-required, so `backends`/`status` calls don't need them;
- `dry_run: true` on start/download (and `ai_search index`) returns
  `{dry_run: true, plan: {tool, ...}}` and runs/downloads/indexes
  nothing, succeeding even with no backend installed;
- `backend: "cloud"` (or a cloud model/backend id) without
  `allow_cloud: true` is refused with
  `structuredContent.code == "cloud_opt_in_required"` naming
  `allow_cloud`, before any availability check -- including tools
  with no cloud backend at all;
- a real start forcing an unavailable backend fails honestly with
  `code == "no_backend"` plus the `backends` array instead of faking
  a job. Declared fallbacks (ffmpeg vidstab/scene/silencedetect/
  afftdn/minterpolate, filename search) make autodetect succeed, so
  the no_backend steps force a specific unavailable backend.

Cases 70-83 assume CI has no AI backend/model installed (same
assumption as `59-transcribe-gate`); the success path (job
progress/result applied to the timeline) needs a real backend
fixture and is not pinned by these cases. Case 69 pins the measured
`tools/list` page split of the real registry (ai tools straddle the
50-tool page boundary; `agentic` registers last).

Phase 14 `models` golden (69-71) likewise assume an empty HOME: no
installed/partial fixture, `download`/`install_deps` always return a
pollable job (terminal-failed when setup cannot run), Vosk download
is `unsupported` with the Settings route, and remove/cache cleanup
are confirm-first. Phase 19 `agentic` (69-70): `enable`/`pause`/
`resume`/`disable`/`status`/`events`; while enabled, each successful
mutation appends to the event trail and pushes one
`notifications/agentic/event` AFTER the tool response; while paused,
mutations are refused with `agentic_paused`.
