<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCP conformance baseline (Phase 1)

How to run the official
[`modelcontextprotocol/conformance`](https://github.com/modelcontextprotocol/conformance)
suite against mcplive, what is expected to pass in Phase 1, and which
failures are acceptable (baselined) at this stage. This is the Phase 1
acceptance gate from PLAN.md: *suite running on both revisions with a
versioned baseline* — not 100% pass. The baseline only shrinks: a new
failure breaks the run, and a baselined scenario that starts passing
also breaks it (stale entry must be removed).

Verified against the published package on 2026-12-26:
`@modelcontextprotocol/conformance` **0.2.0** (`--version`, `server
--help`, `list --server --spec-version …`). Pin that version in CI and
bump deliberately; scenario sets change between releases.

## How the suite reaches mcplive

The suite tests a server **over HTTP only** (`server --url …`); there
is no stdio mode. Phase 1 provides exactly the endpoint it needs:
headless HTTP on loopback (`--mcp-http <port>`, token from
`MCPLIVE_MCP_TOKEN`, see PROTOCOL.md / A6+A7).

One friction point: mcplive requires `Authorization: Bearer <token>`
on HTTP, and the conformance CLI has no option to send one. Do **not**
weaken the product for the suite (no no-auth flag). Instead run a
throwaway loopback proxy that injects the header — the suite talks to
the proxy, the proxy talks to mcplive, and the token never leaves the
machine:

```sh
# 1. Build (see build.md), then start the server under test.
MCPLIVE_MCP_TOKEN=conformance-dev-token \
QT_QPA_PLATFORM=offscreen \
  ./build/bin/kdenlive --mcp --mcp-http 8765 &

# 2. Inject the bearer token (stdlib-only proxy, dev/CI use only).
python3 - <<'EOF' &
import http.client, http.server
class Proxy(http.server.BaseHTTPRequestHandler):
    def _forward(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        conn = http.client.HTTPConnection('127.0.0.1', 8765, timeout=30)
        headers = {k: v for k, v in self.headers.items()
                   if k.lower() not in ('host', 'content-length')}
        headers['Authorization'] = 'Bearer conformance-dev-token'
        conn.request(self.command, self.path, body, headers)
        resp = conn.getresponse(); data = resp.read()
        self.send_response(resp.status)
        for k, v in resp.getheaders():
            if k.lower() not in ('transfer-encoding', 'content-length'):
                self.send_header(k, v)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers(); self.wfile.write(data)
    do_GET = do_POST = do_DELETE = _forward
    def log_message(self, *args): pass
http.server.ThreadingHTTPServer(('127.0.0.1', 8766), Proxy).serve_forever()
EOF

# 3. Both revisions, each at its own wire version, with baselines.
npx @modelcontextprotocol/conformance@0.2.0 server \
  --url http://127.0.0.1:8766/mcp \
  --spec-version 2025-11-25 \
  --expected-failures tests/mcp/conformance-baseline-2025-11-25.yml \
  -o results/conformance-2025-11-25

npx @modelcontextprotocol/conformance@0.2.0 server \
  --url http://127.0.0.1:8766/mcp \
  --spec-version 2026-07-28 \
  --expected-failures tests/mcp/conformance-baseline-2026-07-28.yml \
  -o results/conformance-2026-07-28
```

Notes:

- `--requirements <revision>` instead of `--spec-version` runs exactly
  the frozen requirement set of that revision (what "conforming to
  2026-07-28" meant at release). Use `--spec-version` for day-to-day
  completeness; use `--requirements` when making a conformance claim.
  A scenario in both sets must pass **twice**, once per wire version.
- Single scenario while debugging:
  `… server --url … --scenario server-initialize --spec-version 2025-11-25`.
- Results land in `results/server-<scenario>-<timestamp>/checks.json`
  (plus wire-schema checks validating every message against the spec
  JSON Schema). `results/` is never committed; triage from
  `checks.json`, then update the baseline in the same commit as a fix.
- Prefer per-check baselining (`- scenario:check-id`, id copied from
  the runner output) over whole-scenario entries once real results
  exist: baselining a whole scenario to excuse one check stops
  enforcing the rest. Mind the YAML space trap: `- scenario:check-id`
  is a string, `- scenario: check-id` is a mapping and is rejected.
- The GitHub Action (`modelcontextprotocol/conformance@v0.2.0`, mode
  `server`, inputs `url` / `expected-failures` / `spec-version`) can
  replace the `npx` calls in CI once a CI build of mcplive exists.

## Measured results (Phase 1, 2026-12-26) and Phase 2 note

**Status: measured.** Suite 0.2.0 ran against the real server over
HTTP (token-injecting loopback proxy, above) on both revisions;
both baselines are green ("all failures are expected"). Legacy
2025-11-25: 9 scenarios pass (initialize, session-lifecycle, ping,
tools-list, resources-list, prompts-list, completion-complete,
logging-set-level, dns-rebinding-protection). Remaining failures
are fixture tools/prompts/MRTR the suite calls by name — expected
for an application server, grouped in the YAML baselines.

**Phase 2:** A7 closes the modern gap (`server-stateless`: `_meta`
validation + HTTP 400/404/`-32020` status mapping). When that
lands, remove `server-stateless` from
`tests/mcp/conformance-baseline-2026-07-28.yml` and re-run both
revisions; a stale entry fails the run by design, which is the
signal the gap is actually closed. Do not remove it before the
re-run proves it.

Why so many expected failures? mcplive is an *application* server, not
the suite's everything-server fixture. Many scenarios probe features
or fixture tools mcplive deliberately does not have yet (prompts,
sampling, elicitation, SSE streams, image/audio tool results…).
Failing those is correct behaviour for this phase; the baseline
records *why*, grouped by the phase that will un-baseline them.

### Expected to pass (both revisions unless noted)

| Scenario | Why it should pass in Phase 1 |
|---|---|
| `server-initialize` (legacy) | initialize negotiation + capabilities since Phase 0 |
| `server-session-lifecycle` (legacy) | `Mcp-Session-Id` issue/validate/404 (A6) |
| `logging-set-level`, `ping` (legacy) | implemented (A1); golden 17/05 |
| `server-stateless` (modern) | discover + per-request `_meta`, no session (A1) |
| `sep-2164-resource-not-found` (modern) | unknown uri → `-32602` modern (golden 22) |
| `caching` (modern) | `ttlMs`/`cacheScope` on lists (A1); golden 22 |
| `completion-complete` | empty values, total 0 (A1); golden 16 |
| `tools-list` | registry + cursor pagination (A1/A2); golden 03/10/18 |
| `tools-call-error` | validation/no-project `isError` results; golden 19/20 |
| `resources-list`, `resources-read-text` | frozen URIs, JSON text contents (A3); golden 11/12 |
| `prompts-list` | empty array, method exists (A1); golden 15 |
| `dns-rebinding-protection` | loopback bind + `Origin`/`Host` validation (A6, Phase 0) |

Uncertain — first run decides, do not pre-baseline:
`tools-call-simple-text` (depends on which tool the scenario calls;
`app_status` returns text+structured, read tools without a project
return `isError`), `json-schema-2020-12` (our schemas are plain
2020-12-compatible objects, but preservation checks may probe fields
we do not emit), `http-header-validation` /
`http-custom-header-server-validation` (modern; A6 validates
`MCP-Protocol-Version` — `Mcp-Method`/`Mcp-Name` header validation is
not in the Phase 1 contract and may need a follow-up).

### Baselined as acceptable failures in Phase 1

Grouped by reason; the YAML files carry the same grouping.

- **Fixture content types we do not produce yet** (Phase 5
  perception/frames): `tools-call-image`, `tools-call-audio`,
  `tools-call-embedded-resource`, `tools-call-mixed-content`,
  `resources-read-binary`.
- **Prompts are Phase 5**: `prompts-get-simple`,
  `prompts-get-with-args`, `prompts-get-embedded-resource`,
  `prompts-get-with-image`. (`prompts-list` already passes: empty.)
- **No resource templates/subscriptions yet**:
  `resources-templates-read` (templates list is empty in Phase 1),
  `resources-subscribe`, `resources-unsubscribe` (legacy; modern uses
  `subscriptions/listen`, Phase 3+ live GUI).
- **Server→client requests not in v1** (PLAN.md: no Sampling;
  elicitation only where a later phase needs confirmation):
  `tools-call-sampling`, `tools-call-elicitation`,
  `elicitation-sep1034-defaults`, `elicitation-sep1330-enums`, and
  the modern `input-required-result-*` family (MRTR).
- **Progress/logging during a call** (Phase 2+ long operations):
  `tools-call-with-progress`, `tools-call-with-logging`.
- **SSE streams** (GET → 405 by design in Phase 1, A6):
  `server-sse-polling`, `server-sse-multiple-streams`.

Anything failing that is **not** in the baseline and not listed as
uncertain above is a Phase 1 bug. Anything in the baseline that
passes must be removed from the YAML in the same commit that made it
pass — the suite enforces this (stale entry = exit 1).

## Relationship to the golden harness

`tests/mcp/harness.py` (22 golden cases) is the fast, offline,
stdio-level contract test that runs anywhere; this conformance suite
is the slower, HTTP-level, spec-schema-validating gate. Both must be
green (modulo baseline) for Phase 1 acceptance. When they disagree,
the conformance `checks.json` wire-schema errors win: they validate
against the dated spec schema our golden cases deliberately
under-pin.

## Phase 7 audit — modern baseline (2026-12-29)

Every entry in `conformance-baseline-2026-07-28.yml` re-audited
against the Phase 6 code. **No entry was removed**: the suite
fails on stale entries, so removal requires a green re-run, not
code inspection. What changed is the justification — the Phase 1
reasons were stale and, in places, embarrassing ("prompts are
Phase 5", "MRTR not in v1") for features that have existed for
phases. Verdicts:

| Group | Verdict |
|---|---|
| `server-stateless`, `tools-call-simple-text`, `tools-call-error`, `resources-read-text` | Fixture-gated. Stateless wire, text/error tool results and text resources all work (golden); the scenarios call everything-server fixture tools by name, which a real editor must not ship. Justified. |
| `tools-call-image` | **Candidate.** Real image blocks since Phase 5 (`preview_frame`, `contact_sheet`); likely still fixture-gated by tool name. |
| `tools-call-audio`, `tools-call-embedded-resource`, `tools-call-mixed-content`, `resources-read-binary` | Not produced, by design: waveform is numeric peaks, no embedded/mixed results, no binary resources yet (frame resource is a Phase 7 follow-up). Justified; revisit if a tool ever needs them. |
| `prompts-get-simple`, `prompts-get-with-args` | **Candidate.** 8 workflow prompts, list+get both eras (golden 52); fixture-gated by prompt name. |
| `prompts-get-embedded-resource`, `prompts-get-with-image` | Not produced (text prompts). Justified. |
| `resources-templates-read` | Templates list is empty; frame template pending. Remove only after it lands and a re-run passes. |
| `input-required-result-*` (elicitation/state family) | **Candidate.** MRTR elicitation implemented Phase 3 (`resultType: input_required`, `inputRequests`, HMAC-bound `requestState`, tamper/expiry rejected) but reachable only via destructive confirmation, not fixture tools. |
| `input-required-result-basic-sampling`, `-basic-list-roots` | Deliberately not implemented (PLAN: no Sampling in v1; allowed-roots instead of client roots). Permanent justification. |
| `tools-call-with-progress` | **Candidate.** Progress notifications implemented Phase 6 (`_meta.progressToken` bound to job/task progress); fixture-gated. |

### Tasks extension supersets (Phase 6)

`capabilities.extensions["io.modelcontextprotocol/tasks"]` is
advertised only on modern `server/discover`. The dated extension
schema is not in this repo; implementation follows MCP tasks
vocabulary. Two deliberate supersets vs the plan's research note
(modern has no `tasks/list`/`tasks/result`): both are implemented
non-blocking (`tasks/result` returns current state + poll hint
instead of blocking; `tasks/list` enumerates known tasks). Risk:
a strict client/conformance check may flag unknown methods only
if it probes them expecting `-32601` — unlikely, and both are
useful. Recommendation: keep, document here, and drop only if a
conformance run or a real client objects. `ttl`/`pollInterval`
units (assumed ms) and empty capability object sub-flags remain
unverified against the dated schema — honest under-pinning.

### Re-run 2026-12-31 (acceptance)

Suite 0.2.0 (still latest on npm) re-run on both revisions against
the integration build (`8fcc55b`) via the proxy recipe above.
Legacy 2025-11-25: 31 active scenarios, 43 checks pass / 21 fail,
all 21 failures single fixture-name checks. Modern 2026-07-28:
37 scenarios, 77 pass / 28 fail after the fix below (31 before).
Every `wire-schema-valid` check passes on both wires.

One real bug was hiding inside the whole-scenario
`server-stateless` baseline: the server advertised
`resources.subscribe=true` on HTTP while `subscriptions/listen`
answered -32601 there (the HTTP transport cannot push; only
stdio/GUI register a notifications client). Fixed by advertising
`subscribe=false` on transports without a registered notifications
channel; the three subscription checks now SKIP instead of FAIL,
and `server-stateless` is narrowed to its four fixture-gated
checks. Baselines are now per-check throughout.
`input-required-result-missing-input-response` and
`-ignore-extra-params` are WARNING-only but stay baselined: the
runner counts WARNING as a failure for baseline matching.
`server-sse-polling` (not in the active suite) passes a forced
single-scenario run, so its entry was removed as stale.

### Next run checklist

1. Re-run both revisions (proxy recipe above); triage
   `checks.json`.
2. Any failure outside the baseline is a bug; any baseline entry
   that passes must leave in the same commit.
3. `--requirements <revision>` (48/69 frozen scenarios) has no
   baseline yet; it needs its own triage before any conformance
   claim.
