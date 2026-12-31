# Agentic session history: JSONL, replay, export

Phase 19 (live agentic mode) needs a visible trail of what the agent
did: which steps ran, which were refused or undone, and how the
document revision moved. `src/mcp/agenticaudit.h/.cpp`
(`Mcp::AgenticAudit`) is that history layer: an append-only JSONL
session log, a loader, a visual-replay planner/player, and exporters.
It is QtCore-only and has no dependency on the document model, the
tool registry, or the GUI, so the headless server, the GUI session,
and tests can all use it.

> Status: the module exists but is **not wired in yet**. Nothing
> records into it, it is not in `src/mcp/CMakeLists.txt`, and there is
> no `kdenlive://audit` resource or GUI trail view. "Integration"
> below is the exact remaining work; everything else in this file
> describes implemented, unit-testable behavior of the module itself.

## Relationship to the existing audit log

`permissions.h` `auditLog()` already writes one compact JSON line per
finished tool call (`{ts, tool, ok, permission_mode, args}`) to
stderr and optionally `MCPLIVE_MCP_AUDIT_LOG`. That is a flat
forensics log. This module is the session-scoped history the agentic
window shows, and it closes the gaps `security.md` §7 lists honestly:
session markers, step start vs. finish, refusals, pause/resume,
undo/redo of agent steps, and `revision_before`/`revision_after` per
step. It does not replace `auditLog()`; an integrator records into
both, or migrates `auditLog()` to record here and keeps stderr as one
sink. Legacy `auditLog` lines load through this module (imported as
`step_completed`/`step_failed`, permission mode kept in `details`),
so old audit files can be replayed and exported too.

## On-disk format (schema v1)

JSON Lines: one compact JSON object per line, UTF-8, append-only.

```json
{"v":1,"seq":1,"session_id":"…","ts":"2026-12-29T23:47:33.000Z","kind":"session_started","summary":"agent connected"}
{"v":1,"seq":2,"session_id":"…","ts":"…","kind":"step_started","tool":"timeline","step_id":"s1","summary":"split clip at 00:12","revision_before":41,"args":{"action":"split","at_frame":300}}
{"v":1,"seq":3,"session_id":"…","ts":"…","kind":"step_completed","tool":"timeline","step_id":"s1","ok":true,"revision_after":42,"duration_ms":87}
```

| Field | Meaning |
| --- | --- |
| `v` | Schema version (1). Newer files load best-effort with a warning. |
| `seq` | Monotonic within the file; resumed across restarts when appending. |
| `session_id` | UUID per agent session (one `Log` instance). |
| `ts` | UTC, ISO-8601 with milliseconds. |
| `kind` | See table below. Unknown kinds are preserved verbatim (`kindRaw`). |
| `tool` / `step_id` | MCP tool name; integrator-chosen stable id pairing start/finish. |
| `summary` | One human-readable line for the trail UI. |
| `ok` | Outcome, when the kind has one. |
| `revision_before` / `revision_after` | Document revision around the step. |
| `duration_ms` | Step wall time. |
| `args` / `details` | Summarized, never raw (see Redaction). |

Optional fields are omitted when unset. Kinds: `session_started`,
`session_ended`, `step_started`, `step_completed`, `step_failed`,
`step_refused` (permission/confirmation/revision gate said no),
`step_undone`, `step_redone`, `paused`, `resumed`, `note`.

### Recording

`AgenticAudit::Log` is one session: in-memory ring (default cap
10 000 events, oldest dropped and counted; the file keeps
everything) plus an optional JSONL file. The file is opened in
append mode and flushed per record, so a crash loses at most the
record being written. Parent directories are **not** created
implicitly — `setFilePath()` fails with an actionable error, and
probes writability at setup so failures surface before the session,
not mid-step. A file failure never loses the in-memory record; it is
reported via `lastError()` / the `fileOk` out-parameter. Recording
with no file (user opted out of persistence, tests) is supported.
`record()` is mutex-guarded and callable from any thread; it stamps
`seq`/`session_id`/`ts` and summarizes `args`/`details`.
Convenience methods (`beginSession`, `stepStarted`, `stepFinished`,
`stepRefused`, `paused`, `resumed`, `note`, `endSession`) keep call
sites to one line.

### Loading

`parseJsonLines()` / `loadFile()` never fail on content: blank lines
are ignored, corrupt lines (e.g. a crash-truncated last line) are
skipped and reported in `LoadResult::errors` with line numbers,
newer-schema and seq-regression lines produce `warnings`, and file
order is preserved as the truth. `filterEvents()` selects by session
and/or kind; `computeStats()` gives counts, span, and tools used.

## Redaction

Same rules as the audit log (`permissions.cpp` `summarizeArgs`), so
history, audit log, and confirmation summaries all show the same
thing: values under credential-looking keys (`token`, `password`,
`secret`, `authorization`, `api_key`, `apikey`, `credential`) become
`<redacted>`, strings truncate at 200 chars, arrays at 20 entries,
nesting at depth 3. Applied on record **and again on export**, so
exporting a foreign history file cannot leak values stored raw. The
history records what was asked, not a copy of the payload — which is
also why replay cannot re-execute (below). The file is append-only by
convention, not tamper-evident: anything running as the user can edit
it. It is a trail/forensics aid, not a security boundary; keep it
where the audit log would go and treat summaries as user-visible
text (filenames and titles the agent touched are in there).

## Replay

Replay is **visual**: re-presenting recorded steps in order with
their relative timing — ghost cursor, step list lighting up, undo
trail — in the agentic window. It **never re-executes tools**: args
are redacted/truncated, destructive calls needed a single-use
`confirm_token` that must not be replayed, and the document has
moved on. Re-running work is a new session through the normal
permission gate, not a replay.

`buildReplayPlan(events, options)` is a pure function producing
`ReplayStep{event, delayBeforeMs, offsetMs}`:

- `speed` (clamped 0.1–100) scales recorded gaps; `instant` zeroes
  them for manual stepping.
- `maxGapMs` (default 2500) caps idle thinking time between steps;
  `minGapMs` floors the delay; `defaultGapMs` (350) covers missing or
  equal timestamps.
- Session markers are excluded by default; failed/refused steps and
  notes are included by default — they are part of the story. All
  three are options.

`Replayer` plays a plan on a `QTimer` (GUI thread / any thread with
an event loop), invoking a per-step callback; `pause()`/`resume()`,
`stop()`, and `stepOnce()` map onto the window's transport controls.
Callbacks may pause/stop reentrantly. Pause does not preserve the
pending step's remaining delay — resume re-waits that step's full
(capped) delay, imperceptible at replay pacing.

## Export

`exportEvents(events, format)` / `writeExport(...)` (atomic via
`QSaveFile`, parent must exist):

| Format | Name | Contents |
| --- | --- | --- |
| `Json` | `json` | `{schema, v, exported_at, stats, events[]}` — machine-readable bundle. |
| `JsonLines` | `jsonl` | Same lines as the on-disk history; loadable by `parseJsonLines`. |
| `Markdown` | `markdown` | Session report: stats header + step table (seq, time, kind, tool, ok, revision, summary). |
| `Csv` | `csv` | One row per event for spreadsheets; args/details intentionally omitted. |

`exportFormatFromName()` accepts `json`, `jsonl`/`ndjson`,
`markdown`/`md`, `csv`. Suggested default filename:
`mcplive-session-<session_id>.<ext>` via `exportFileExtension()`.

## Integration (remaining work, not in this change)

1. Add `mcp/agenticaudit.cpp` to `src/mcp/CMakeLists.txt`.
2. Own one `Log` per MCP session (GUI bridge and headless server);
   choose the file location (e.g. next to `MCPLIVE_MCP_AUDIT_LOG`, or
   an app-data `agentic-history/<session>.jsonl`) and an opt-out.
3. Record at the existing choke points so nothing bypasses the trail:
   `transaction.cpp` (start/finish/refuse with revision before/after
   from `ids.h`), the non-transaction tools that already call
   `auditLog()` directly (render/jobs/transcribe/interchange), and
   pause/resume/undo/redo from the agentic window controls.
4. Serve `kdenlive://audit` (PLAN.md) from `Log::events()` /
   `exportEvents(Json)`, and render the trail + replay transport in
   the agentic window from `buildReplayPlan()` + `Replayer`.
5. Tests (mcptest): record→load round-trip, redaction, legacy-line
   import, corrupt-line tolerance, seq resume on append, replay-plan
   pacing/filtering, export formats. None exist yet — this module
   landed without compiling or tests, per its task constraints.
