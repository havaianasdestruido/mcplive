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
| `38-transition-composition` | crossfade + composition add/update (`composition:<uuid>`) |
| `39-title-create-update` | editable lower-third title create/update |
| `40-subtitles-add-list-export` | subtitle frames add/list, SRT export, transcription gate (Phase 6) |
| `41-audio-volume-loudness` | volume dB, loudness measure + dry-run adjust, fade |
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
