<!-- SPDX-FileCopyrightText: 2026 Kdenlive contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->

# Render benchmark & golden frames (Phase 16)

Index of this directory: what each piece is, and the order to run them in —
**generate the project → render it → compare every frame (and the audio)
against the golden reference → update the golden only through the reviewed
procedure → benchmark render time/memory and publish per release.**

The idea: a short, dense test project (5 s, 125 frames, 25 fps, 1280×720)
exercises transitions, alpha compositing, keyframed effects, titles and
audio mixing. CI renders it on every PR and compares **all** frames against
stored golden frames, so a rendering regression that only shows for a few
frames cannot slip through a spot check; the same render is timed so
performance regressions are visible per release.

Deeper docs (in `dev-docs/mcp/`):

- `render-benchmark.md` — the full guide: interpreting failures, CI design,
  limitations, integration checklist.
- `frame-diff-tolerances.md` — why the tolerances in `tolerances.json` have
  the values they have, and how to recalibrate them.
- `benchmark-publishing.md` — the per-release publication contract for
  `report_benchmark.py`.

## Status (read this first)

These pieces were built in parallel against agreed contracts and have **not
yet been proven end to end**: the project has never been rendered by a real
`kdenlive`/`melt` build, `golden/` intentionally ships **without frames**
(the first real set comes from a real render, in its own reviewed commit),
the tolerances are initial/uncalibrated (`calibration.status:
"initial-uncalibrated"` in `tolerances.json`), and the CI workflow
(`.github/workflows/render-benchmark.yml`) has never run. Known seams
between the pieces are listed at the bottom — the commands below already
route around them; do not "simplify" a command without checking that list.

## Layout

```text
tests/render-benchmark/
├── README.md               this index
├── project/                the 5 s reference project (generated, see below)
│   ├── gen_project.py      deterministic generator (Python 3 stdlib only)
│   ├── benchmark.kdenlive  generated project — never edit by hand
│   ├── media/              generated PNG/WAV/title assets (relative paths)
│   └── README.md           timeline layout, what each second exercises
├── benchmark.py            render N times; wall time / fps / peak memory → JSON
├── compare_frames.py       every frame vs golden dir or reference video
├── compare_audio.py        audio track vs reference (level + waveform)
├── update_golden.py        install/verify the golden set (explicit, reviewed)
├── golden/                 golden frames + manifest.json (ships empty)
│   ├── README.md           update procedure + review checklist
│   └── .gitattributes      PNGs binary, manifest text
├── tolerances.json         frame-diff tolerance profiles (machine-readable)
├── evidence_report.py      compare_frames JSON → self-contained HTML evidence
├── report_benchmark.py     benchmark JSONs → publishable Markdown history
└── selftest.py             synthetic end-to-end test of the compare/update logic
```

Everything is Python 3 standard library only, except: `compare_frames.py`,
`compare_audio.py` and `selftest.py` need `ffmpeg`/`ffprobe` on `PATH`
(Pillow is used opportunistically by `compare_frames.py` for speed —
`--no-pil` forces the stdlib engine, which computes identical numbers);
`benchmark.py` needs a built `kdenlive` (MCP backend) or `melt` (melt
backend) and optionally `ffprobe`. Peak-memory measurement is Linux
(`/proc` PSS/RSS); elsewhere only rusage is reported.

All commands below run from the **repository root** unless stated otherwise.

## The pieces

| File | What it does | Exit codes |
|---|---|---|
| `project/gen_project.py` | Regenerates `benchmark.kdenlive` + `media/` deterministically (fixed UUIDs/seeds, no network). `--check` regenerates into a temp dir and compares byte for byte + validates structure. | 0 ok, ≠0 drift/invalid |
| `benchmark.py` | Renders the project N times via MCP (`kdenlive --mcp`, default) or `melt`; reports median/min/mean/max/stdev of wall time, effective fps, realtime factor, peak memory (process tree), CPU time; versioned JSON (`mcplive.render-benchmark` v1). Startup is measured separately and excluded from wall time. `--dry-run` prints the plan without rendering. | 0 ok, 1 a repetition failed, 2 usage/config |
| `compare_frames.py` | Decodes **every** frame of a rendered video and of the reference (golden PNG dir or another video) to RGB24; per-frame MAE / PSNR / % pixels over delta / SSIM (ffmpeg `ssim` filter). Any frame outside tolerance = divergence. `--json` writes the full report. | 0 within tolerance, 1 divergence, 2 usage/IO |
| `compare_audio.py` | First audio stream vs reference: sample rate/channels/duration (ffprobe), loudness/peak (`volumedetect`), global RMS + Pearson correlation, and 100 ms window correlation/RMS so local damage can't hide in the average. `--json` writes the report. | 0 pass, 1 regression, 2 usage/IO |
| `update_golden.py` | `update`: install a new golden set from a directory of PNG frames — requires `--reason` (≥10 chars, recorded) and `--version`, refuses to overwrite without `--force-overwrite`, refuses under CI without `--allow-ci`, validates every PNG and writes `golden/manifest.json` (hashes, history chain). `verify`: manifest × disk integrity check. | 0 ok, 2 invalid input, 3 overwrite/CI refused, 4 integrity |
| `tolerances.json` | Profiles `lossless` (strict), `lossy-ci` (PR gate default), `cross-machine`, plus hard-fail limits and the soft-failure budget. **Not yet read by `compare_frames.py`** — pass the profile values as flags (see step 4). | — |
| `evidence_report.py` | Turns a `compare_frames.py --json` report into one self-contained HTML file (golden × actual × diff side by side, worst first) for the CI artifact / PR, plus an optional Markdown summary. Exit 0 whenever the report was written, even on failure — the compare step is the gate. | 0 written, 1 only with `--exit-code-on-fail`, 2 unreadable input |
| `report_benchmark.py` | Aggregates archived `benchmark.py` JSONs into the Markdown release history: median per release/machine/scenario, deltas vs previous release **on the same machine only**, ⚠️ regression flags. | 0 ok, 1 regression with `--fail-on-regression`, 2 invalid input |
| `selftest.py` | Generates synthetic videos with ffmpeg and proves the infrastructure passes identical/lossy-re-encoded content and **detects deliberate breakage** (inverted colours, black half, time shift, wrong audio…). Also exercises the sibling modules when present. Run it before trusting a compare result. | 0 pass, 1 check failed, 2 environment |

## Order of use

### 0. Sanity-check the infrastructure itself

No build needed; needs `ffmpeg`/`ffprobe`. ~15–20 s on a slow VM.

```sh
python3 tests/render-benchmark/selftest.py
```

### 1. Generate (or verify) the reference project

The generated project and media are committed; you only regenerate after
changing `gen_project.py`. Never edit `benchmark.kdenlive` by hand.

```sh
python3 tests/render-benchmark/project/gen_project.py --check   # verify, write nothing
python3 tests/render-benchmark/project/gen_project.py           # regenerate in place
```

Generation takes ~10–20 s (pure-Python pixel synthesis). The project
references its media by relative path (`media/...`), so render with
`tests/render-benchmark/project/` as the working directory or pass the
project path in a way that keeps that resolution — the commands below do.
Titles/dynamic text use the **DejaVu Sans** font; a machine without it
rasterizes text differently and the frame diff will (correctly) complain.

### 2. Render the project

There is no render script in this directory — rendering is done by the
fork itself. Two equivalent routes:

```sh
# A) Through the editor binary (what CI does; kdenlive_render under the hood)
cd tests/render-benchmark/project
xvfb-run -a /path/to/build/bin/kdenlive --render benchmark.kdenlive /tmp/render.mp4
cd -

# B) Through benchmark.py, which also times it (step 6) — keep the output:
python3 tests/render-benchmark/benchmark.py \
    --project tests/render-benchmark/project/benchmark.kdenlive \
    --kdenlive-bin /path/to/build/bin/kdenlive \
    -n 1 --warmup 0 --keep-outputs --output-dir /tmp/bench-out
# → /tmp/bench-out/run-01.mp4
```

`benchmark.py --dry-run` prints the exact render commands without running
them — use it to check a plan on a machine with no build. The melt backend
(`--backend melt --melt-bin melt`) measures MLT alone, without the editor.

### 3. Verify the golden set before comparing

```sh
python3 tests/render-benchmark/update_golden.py verify
```

An empty set (the current state) verifies OK with a warning — comparisons
in step 4 only become meaningful once the first real golden set is
installed (step 5). PNGs without a manifest are an integrity failure.

### 4. Compare frames and audio

Frame comparison against the golden directory. The flags below are the
`lossy-ci` profile from `tolerances.json` spelled out, because
`compare_frames.py` does not read that file yet and its built-in defaults
differ:

```sh
python3 tests/render-benchmark/compare_frames.py /tmp/render.mp4 \
    --golden-dir tests/render-benchmark/golden \
    --max-mae 1.0 --min-psnr 38 --pixel-threshold 16 \
    --max-diff-pct 0.5 --min-ssim 0.98 \
    --json /tmp/frame-report.json
echo "exit=$?"   # 0 = within tolerance, 1 = divergence, 2 = usage/IO error
```

For a lossless candidate render use the `lossless` profile instead
(`--max-mae 0.10 --min-psnr 50 --pixel-threshold 2 --max-diff-pct 0.05
--min-ssim 0.999`) — preferred when render time allows, since it takes the
encoder out of the comparison. Comparing two renders directly also works:
replace `--golden-dir …` with the reference video as second positional
argument. There is deliberately **no temporal alignment**: a clip shifted
by one frame is a regression and must fail.

Audio comparison against the reference render (keep a known-good
`golden.mp4` next to wherever you archive renders; there is no committed
audio reference yet — see seams):

```sh
python3 tests/render-benchmark/compare_audio.py golden.mp4 /tmp/render.mp4 \
    --json /tmp/audio-report.json
```

If frames diverge, produce the visual evidence for the PR/artifact:

```sh
python3 tests/render-benchmark/evidence_report.py /tmp/frame-report.json \
    -o /tmp/evidence-report.html --summary-md /tmp/evidence-summary.md
```

### 5. Update the golden frames (explicit, reviewed — never automatic)

Updating the reference is the act that *accepts* a rendering change. CI
never does it (the workflow's manual `generate-golden` mode only uploads a
candidate artifact for review). Procedure, in short — full checklist in
[`golden/README.md`](golden/README.md):

```sh
# 1. Render a known-good build (step 2), then extract ALL frames, gapless:
mkdir -p /tmp/golden-frames
ffmpeg -i /tmp/render.mp4 /tmp/golden-frames/frame_%04d.png

# 2. Preview the change (validates PNGs, shows added/removed/changed):
python3 tests/render-benchmark/update_golden.py update \
    --source /tmp/golden-frames \
    --reason "why the reference is changing, in a full sentence" \
    --version "mcplive 26.08.0 (abc1234)" \
    --expected-frames 125 --dry-run

# 3. Install it (add --force-overwrite when replacing an existing set):
python3 tests/render-benchmark/update_golden.py update \
    --source /tmp/golden-frames \
    --reason "why the reference is changing, in a full sentence" \
    --version "mcplive 26.08.0 (abc1234)" \
    --expected-frames 125 --force-overwrite

# 4. Verify, eyeball the frames, commit golden/ + manifest in its own PR:
python3 tests/render-benchmark/update_golden.py verify
```

Decide Git LFS **before** the first real set lands (125 PNGs at 720p are
tens of MB); `golden/.gitattributes` only marks binary/text, it does not
enable LFS. Do not use `compare_frames.py --write-golden` to populate
`golden/` — it writes `frame_%06d.png` + `golden.json`, a different naming
and manifest than `update_golden.py`'s `frame_%04d.png` + `manifest.json`;
one directory, one format (the compare step accepts any `frame_*.png`, so
the `update_golden.py` set works with `--golden-dir` as-is).

### 6. Benchmark render performance

```sh
python3 tests/render-benchmark/benchmark.py \
    --project tests/render-benchmark/project/benchmark.kdenlive \
    --kdenlive-bin /path/to/build/bin/kdenlive \
    -n 5 --warmup 1 --label "$(git rev-parse HEAD)" \
    --json-out /tmp/render-benchmark.json
```

Always pass `--project` explicitly (see seams). Read the **median**, compare
only runs on the same machine with the same project hash (both are in the
JSON), and treat shared-runner numbers as coarse regression detection, not
micro-optimization. `--backend melt` separates MLT/encoder cost from editor
overhead; outputs are deleted after measuring unless `--keep-outputs`.

Per release, archive the raw JSONs and regenerate the history — never edit
an archived run, the Markdown is a regenerable view (contract in
`dev-docs/mcp/benchmark-publishing.md`):

```sh
mkdir -p tests/render-benchmark/results/<release>
cp /tmp/render-benchmark.json tests/render-benchmark/results/<release>/<machine>-1.json
python3 tests/render-benchmark/report_benchmark.py tests/render-benchmark/results/ \
    -o dev-docs/mcp/benchmark-history.md --fail-on-regression
```

(`results/` and `benchmark-history.md` are created by the first real
publication; they don't exist yet.)

### 7. CI

`.github/workflows/render-benchmark.yml` builds the fork in an Arch
container (the Qt/KF/MLT versions required don't exist in the hosted
runners' apt), renders the project, extracts all frames, compares against
`golden/`, and always uploads an evidence artifact (mp4, frames, diffs,
JSONs, versions) with the benchmark table in the job summary. Landing it
needs a credential with the `workflows` scope and Actions enabled on the
fork — see the header comment in the YAML. Manual dispatch with
`mode=generate-golden` uploads candidate frames for the step-5 review; the
workflow itself never commits.

## Known seams (integration TODOs)

The pieces were written in parallel; these mismatches are real and the
commands above already work around them. Fixing one means updating this
index in the same change:

1. **Project path**: the project is `project/benchmark.kdenlive`, but
   `benchmark.py` defaults to a `reference-5s.kdenlive` next to itself and
   the CI workflow searches for `project.kdenlive` (then any `*.kdenlive`).
   → Always pass `--project` to `benchmark.py`; align the names.
2. **Compare CLI in CI**: the workflow calls
   `compare_frames.py --golden … --actual … --diff-dir … --report …`; the
   real CLI is `compare_frames.py RENDERED --golden-dir DIR --json FILE`.
   → Fix the workflow's compare step.
3. **Golden format**: `update_golden.py` (`frame_%04d.png` +
   `manifest.json`) vs `compare_frames.py --write-golden`
   (`frame_%06d.png` + `golden.json`). → One naming, one manifest; updates
   only through `update_golden.py`.
4. **`tolerances.json` not consumed**: `compare_frames.py` has its own
   defaults and no hard-fail/soft-budget logic yet. → Teach it to read the
   profile; until then pass the flags as in step 4.
5. **Benchmark JSON schema**: `benchmark.py` emits the nested
   `mcplive.render-benchmark` v1; `report_benchmark.py` expects its
   canonical schema with alias tolerance. → Prove the pair with a real
   JSON, adjust `ALIASES` if needed.
6. **Audio not wired**: nothing calls `compare_audio.py` yet, and there is
   no committed audio reference. → Wire it into CI and decide where the
   reference audio lives.
7. **REUSE coverage**: `tolerances.json` (and future JSONs here) have no
   annotation in `REUSE.toml`. → Add `tests/render-benchmark/**.json`.
8. **Order of firsts**: decide LFS → install first real golden set → pin
   the CI container image by digest (bump digest + golden together).
9. **Acceptance proof**: a deliberate-breakage PR must be blocked by the
   frame gate before Phase 16 counts as done.
