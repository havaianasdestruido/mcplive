<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Render benchmark — publishing format (Phase 16)

How the render benchmark (the versioned 5-second test project, rendered by
`tests/render-benchmark/benchmark.py`) is published per release, and how to
read the numbers without fooling yourself. The aggregator is
`tests/render-benchmark/report_benchmark.py` (Python 3, standard library
only); this document is the contract it implements.

## The one rule

**Only compare the same machine running the same scenario.** Render time
across machines measures the machines, not the release. Every delta,
regression flag and table in the report is computed within a
(machine, scenario) series; there is deliberately no cross-machine ranking
and no single "score".

## Input: one JSON per benchmark run

`benchmark.py` writes one JSON file per run. Canonical schema:

```json
{
  "schema_version": 1,
  "release": "0.2.0",
  "commit": "0123456789abcdef0123456789abcdef01234567",
  "timestamp": "2026-12-29T23:00:00-03:00",
  "machine": {
    "name": "ci-linux-x64",
    "cpu": "AMD Ryzen 7 5800X",
    "cores": 8,
    "ram_gb": 32,
    "gpu": "none (software)",
    "os": "Ubuntu 24.04"
  },
  "results": [
    {
      "scenario": "render-5s-1080p",
      "render_time_s": 12.34,
      "fps": 12.2,
      "peak_memory_mb": 1840,
      "frames": 150,
      "video_duration_s": 5.0
    }
  ]
}
```

| Field | Meaning |
|---|---|
| `release` | Release/tag the binary was built from (`unknown` if absent — avoid). |
| `commit` | Full git SHA; the report shows the first 12 characters. |
| `timestamp` | ISO 8601 start time; orders the history. Without it, releases sort by version. |
| `machine.name` | Stable machine identity. **This is the comparison key** — renaming a machine starts a new series and orphans its history. CI runners get one name per runner class (e.g. `ci-linux-x64`), never the ephemeral hostname. |
| `machine.*` (rest) | Free-form context printed in the report's Machines section. |
| `results[].scenario` | What was rendered (project + preset). Changing the test project or preset means a **new scenario name**, not silently incomparable numbers under the old one. |
| `results[].render_time_s` | Wall-clock render time. Lower is better. Primary metric. |
| `results[].fps` | Rendered frames per second. Higher is better. Derived from `frames / render_time_s` when absent. |
| `results[].peak_memory_mb` | Peak resident memory during the render. Lower is better. |
| `results[].frames`, `video_duration_s` | Used for fps derivation and the realtime factor (video seconds per render second; > 1 means faster than realtime). |

The aggregator also accepts a flat document (metrics at top level, no
`results` list), a top-level list of run documents, and a few field aliases
(`version`, `git_commit`, `wall_time_s`, `peak_rss_mb`, … — see `ALIASES`
in the script). That tolerance is for ad-hoc/local runs; anything published
uses the canonical schema. A result with neither render time nor fps is
skipped with a warning on stderr, never silently zero-filled.

**Run the benchmark at least 3 times per release/machine** and keep every
run's JSON. The report collapses repeated runs of the same
release/machine/scenario to their **median** and shows the run count, so a
single noisy run cannot create or hide a regression.

## Generating the report

```sh
# Everything archived so far, regenerated from scratch (the normal case):
python3 tests/render-benchmark/report_benchmark.py \
    tests/render-benchmark/results/ \
    --output dev-docs/mcp/benchmark-history.md

# One-off check of a candidate against the last release, CI-style:
python3 tests/render-benchmark/report_benchmark.py \
    results/0.2.0/ results/0.3.0-rc1/ \
    --threshold 10 --fail-on-regression
```

Options: `--threshold PCT` (default 10) is the regression limit for render
time and fps; `--memory-threshold PCT` sets a separate limit for peak
memory (default: same as `--threshold`); `--baseline RELEASE` compares
every release against that one instead of against its predecessor (a
machine/scenario series without the baseline release gets no deltas);
`--fail-on-regression` exits 1 when anything is flagged (exit 2 is bad
input). Flagged regressions are also printed to stderr, one per line,
whether or not the flag is given.

## What counts as a regression

Within a (machine, scenario) series, a release is flagged ⚠️ when, versus
the previous release on that machine (or the `--baseline` release):

- median render time **increases** by more than the threshold, or
- median fps **drops** by more than the threshold, or
- median peak memory **increases** by more than the memory threshold.

Improvements are shown as deltas but never flagged. A flag is a prompt to
investigate, not proof: re-run on an idle machine first (thermal throttling
and background load are the usual suspects), then bisect between the two
commits printed in the table. If a regression is real but accepted (a
quality fix that costs time), say so in the release notes next to the
table — the flag stays in the history; it is not edited away.

## Where it gets published

Three places, in this order, per release:

1. **Raw JSON, archived in the repo** at
   `tests/render-benchmark/results/<release>/<machine>-<n>.json` (one file
   per run). Small, diffable, and the report is always regenerable from
   them — the Markdown is a view, never the source of truth. Never edit or
   delete an archived run; a corrected measurement is a new run.
2. **History page**: regenerate `dev-docs/mcp/benchmark-history.md` from
   the whole `results/` tree with the command above and commit it in the
   same PR/release commit as the new JSONs. Regenerating from scratch (not
   appending by hand) is what keeps medians, deltas and flags consistent
   when a late run for an old release arrives.
3. **Release notes** (GitHub Release): paste the report's **Summary** and
   **Latest per machine** sections, and attach the release's raw JSON files
   as release assets so anyone can re-aggregate or audit them. If a
   regression is flagged, the release notes must name it and say whether it
   is accepted or being fixed — shipping a silent ⚠️ is the failure mode
   this format exists to prevent.

Local/ad-hoc runs (a developer's own machine) may be archived under their
machine name — that is useful history — but release notes only quote the
designated reference machines (the CI runner class and any maintainer
machine kept stable for this purpose).

## How to read the report

- **Summary** — flagged regressions first, with the metric, the percentage
  and what it was compared against. "✅ No regressions" means nothing
  worsened beyond the threshold, not that nothing changed.
- **Latest per machine** — the newest release on each machine/scenario
  with deltas. This is the release-notes table.
- **Render time by release** — the matrix: one row per machine/scenario,
  one column per release, ⚠️ on flagged cells. Read across a row only.
- **Full history** — every point with commit, date, fps, memory, realtime
  factor and run count. `—` means the metric was not recorded, not zero.
- **Δ arrows** show direction of the number, not good/bad: ▲ render time is
  bad, ▲ fps is good. The Status column carries the judgement.
- **Runs** below 3, or a machine whose hardware changed mid-history,
  weakens every conclusion from that row — treat single-run deltas under
  ~2× the threshold as noise until re-measured.
