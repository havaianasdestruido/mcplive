<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Render benchmark + golden-frame CI (Phase 16)

This is the complete guide to the Phase 16 render benchmark: a 5-second
reference project, a benchmark runner that measures render time / fps /
memory comparably across versions and machines, and a CI job that renders
the project on every PR and compares **every frame** (plus the audio)
against reviewed golden frames, so a PR that breaks rendering fails with
visual evidence instead of slipping through.

Companion documents, each authoritative for its slice:

- [`frame-diff-tolerances.md`](frame-diff-tolerances.md) — why a render is
  not bit-exact between machines, the four diff metrics, the tolerance
  profiles in `tests/render-benchmark/tolerances.json`, and how to
  calibrate them from real data.
- [`benchmark-publishing.md`](benchmark-publishing.md) — the per-release
  publishing format (archived JSON, history page, release notes).
- [`render.md`](render.md) — the MCP `render`/`jobs` tools the benchmark's
  MCP backend drives.
- `tests/render-benchmark/project/README.md` — timeline layout of the
  reference project, second by second.
- `tests/render-benchmark/golden/README.md` — the golden directory's own
  update procedure and review checklist.

## Status: what exists, what is not proven yet

Phase 16 was built as parallel pieces. As of this writing the pieces exist
but **no end-to-end run has happened**: there was no `kdenlive`/`melt`
binary in the build environment, so the project has never been rendered,
no golden frames exist yet, the CI workflow has never run on GitHub
Actions, and the tolerance numbers are initial, uncalibrated values.
Treat anything below that says "CI does X" as "CI is wired to do X once
the integration seams in the last section are closed and the first real
run is green."

| Piece | File | State |
|---|---|---|
| Reference project (5 s) | `tests/render-benchmark/project/` | Generated deterministically, `--check` green; **never rendered** |
| Benchmark runner | `tests/render-benchmark/benchmark.py` | Tested against fake `kdenlive --mcp` / `melt`; **no real render measured** |
| Frame comparison | `tests/render-benchmark/compare_frames.py` | Compares every frame (MAE/PSNR/diff %/SSIM); defaults not yet reconciled with `tolerances.json` |
| Audio comparison | `tests/render-benchmark/compare_audio.py` | Validated on synthetic audio incl. AAC re-encode |
| Golden management | `tests/render-benchmark/update_golden.py` + `golden/` | Tool tested (29/29); `golden/` intentionally **empty** |
| Tolerances | `tests/render-benchmark/tolerances.json` | `calibration.status: "initial-uncalibrated"` |
| CI workflow | `.github/workflows/render-benchmark.yml` | YAML/bash validated locally; **never run**; needs the `workflows` permission to land |
| Release report | `tests/render-benchmark/report_benchmark.py` | Validated on synthetic JSON; schema adapter may be needed (see seams) |

Acceptance for the phase (from `PLAN.md`) is: CI running on the fork,
benchmark published per release, and a test PR with a deliberate rendering
break being blocked. None of the three is met until the seams are closed.

## The pieces at a glance

```
tests/render-benchmark/
├── project/
│   ├── gen_project.py        deterministic generator (stdlib only)
│   ├── benchmark.kdenlive    generated project, committed
│   ├── media/                generated PNG/WAV/title media, committed
│   └── README.md
├── benchmark.py              render N times, measure time/fps/memory → JSON
├── compare_frames.py         every frame vs golden dir or reference video
├── compare_audio.py          audio track vs reference (level + correlation)
├── update_golden.py          the ONLY way golden frames change (update|verify)
├── golden/                   reference frames + manifest.json (empty for now)
├── tolerances.json           diff profiles: lossless / lossy-ci / cross-machine
└── report_benchmark.py       aggregate benchmark JSONs → publishable markdown
.github/workflows/render-benchmark.yml   build fork, render, compare, evidence
```

Data flow: the project is rendered (benchmark runner locally, workflow in
CI) → frames are extracted → `compare_frames.py` diffs all of them against
`golden/` under a tolerance profile → `compare_audio.py` diffs the audio →
the benchmark JSON is archived per release and aggregated by
`report_benchmark.py`. Updating `golden/` is a separate, explicit,
reviewed act via `update_golden.py`; nothing in CI ever updates it.

## 1. The 5-second reference project

`tests/render-benchmark/project/benchmark.kdenlive`: **125 frames, 25 fps,
1280×720** (`atsc_720p_25`), stereo 48 kHz audio. Five tracks concentrate
the rendering paths a regression would most likely break:

- **V1** backgrounds with four same-track `luma` transitions (dissolve,
  wipe with a generated luma map, reversed dissolve, soft reversed wipe);
- **V2** RGBA overlays with keyframed PiP/rotation/opacity (`qtblend`)
  plus a `dynamictext` frame counter (`#frame#` — changes every frame on
  purpose, so a one-frame shift cannot hide);
- **V3** three titler clips with keyframed transform (slide/scale/rotate/
  opacity);
- **A1/A2** synthetic audio with `mix` crossfades, fades, and keyframed
  `volume`/`gain`/`audiopan`;
- stacked keyframed effects across the timeline: `fade_from_black`,
  `brightness`, `sepia`, `gamma`, `box_blur`, `vignette`, `invert`,
  `affine` (pan/zoom), `fade_to_black` — 44 filters/transitions and 24
  keyframed properties in total.

Everything is synthesized by `gen_project.py` with the Python 3 standard
library only (no network, no external media, no Pillow): fixed UUIDs, no
timestamps, seeded noise. The committed project + media are byte-identical
on every regeneration.

```sh
cd tests/render-benchmark/project
python3 gen_project.py            # (re)generate benchmark.kdenlive + media/
python3 gen_project.py --check    # validate + prove byte determinism
```

Rules:

- **Never edit `benchmark.kdenlive` or `media/` by hand.** Change
  `gen_project.py`, regenerate, and let `--check` prove there is no drift.
  Changing the project changes every golden frame, so it also forces a
  golden update (section 5) in the same reviewed change.
- Resource paths inside the project are relative (`media/...`): render
  with the project directory as working directory (or a runner that
  handles it — see below).
- Titles and `dynamictext` use the **DejaVu Sans** font. If the render
  environment lacks it, Qt's font fallback changes the raster and frames
  diverge. That failure is *correct* behaviour — pin the font in the
  environment, never widen tolerances to absorb font substitution.

## 2. Running the benchmark

`benchmark.py` renders the project N times and reports, per repetition and
aggregated (**median**/min/mean/max/stdev): wall time, effective fps,
realtime factor, peak memory of the whole process tree, CPU time, output
size, and ffprobe metadata. Two backends:

- `--backend mcp` (default): a fresh `kdenlive --mcp <project>` per
  repetition, driven over JSON-RPC stdio (`initialize` → render `start` →
  poll `status`). This measures the real editor path, snapshot included.
  Startup (spawn → `initialize` response, includes opening the project) is
  measured separately and **excluded** from render wall time. The runner
  extends `MCPLIVE_MCP_ROOTS` with the project/output folders and sets
  `QT_QPA_PLATFORM=offscreen` if unset, so it works headless.
- `--backend melt`: `melt` directly with the same encoder parameters as
  the MCP `mp4` format (libx264 crf 23, AAC 160k, faststart). Measures
  MLT/encoder cost without the editor — use it to tell "the editor got
  slower" apart from "MLT/encoder got slower". Wall time is spawn → exit;
  there is no separable startup.

Typical runs:

```sh
# Validate the plan without rendering (missing project/binary = warnings):
python3 tests/render-benchmark/benchmark.py --dry-run

# Real benchmark, MCP backend, JSON archived for the release report:
python3 tests/render-benchmark/benchmark.py \
    --project tests/render-benchmark/project/benchmark.kdenlive \
    --kdenlive-bin build/bin/kdenlive \
    -n 5 --warmup 1 --label "$GITHUB_SHA" \
    --json-out render-benchmark.json

# MLT-only comparison point:
python3 tests/render-benchmark/benchmark.py --backend melt \
    --project tests/render-benchmark/project/benchmark.kdenlive \
    -n 5 --warmup 1 --json-out render-benchmark-melt.json
```

Note the explicit `--project`: the runner's built-in default filename
does not yet match the generated project's name (see integration seams).
Until that is reconciled, always pass `--project`.

Useful flags: `--preset` (MCP only) or `--format {mp4,mkv,webm,mov,mp3,wav}`
+ repeatable `--param k=v`; `--from-frame/--to-frame` for a sub-range;
`--timeout` per repetition (default 600 s; MCP cancels the job before
killing); `--keep-outputs --output-dir DIR` to keep the renders (stable
names `warmup-01.mp4`, `run-01.mp4`, …) — required if you want to extract
golden frames from the same render; outputs are deleted by default.
`--json` puts pure JSON on stdout and the human summary on stderr.
Exit codes: `0` ok (or dry-run), `1` a repetition failed/timed out (JSON
is still written; `--allow-failures` forces 0), `2` usage/configuration
error with a message that says how to fix it.

### How to read the numbers

- **Compare medians, same machine, same scenario.** The JSON
  (`schema: mcplive.render-benchmark`, `schema_version: 1`) records the
  full config, project path/**sha256**/profile, environment (platform, CPU
  model/count, RAM, Python), and every individual run. If the project hash
  or the machine differs, you are not measuring the same thing.
- **Memory**: on Linux the runner samples the process tree via `/proc`
  (default every 0.1 s). The headline peak is the sum of **PSS**
  (`smaps_rollup`) when available — it splits shared pages fairly; the
  fallback RSS sum overcounts them. The method used is in the JSON
  (`peak_memory_method`) alongside both sums; only compare peaks measured
  the same way. Off Linux, only `rusage` of the direct child is available,
  which misses grandchildren (e.g. the render subprocess under the MCP
  server) — treat non-Linux memory numbers as lower bounds.
- **Frame count source** is recorded (`frames_source`): `--frames` →
  MCP job `total_frames` → ffprobe `nb_frames` → estimate from the project
  XML. Effective fps is only as trustworthy as that count.
- The MCP wall time has a floor of one `--poll-interval` (default 0.1 s).
  For a 5 s project that is fine; `--poll-interval 0.02` refines it at the
  cost of more status calls.
- A fresh server per repetition gives clean memory and independent runs,
  but every run pays project-open (reported as `startup_s`, outside the
  wall time) and never measures a warm, already-open editor. That is a
  deliberate trade-off, not an oversight.

Publishing per release (archiving JSONs, the history page, regression
flags, what goes in the release notes) is specified in
[`benchmark-publishing.md`](benchmark-publishing.md). The short version:
archive ≥3 runs per release/machine under
`tests/render-benchmark/results/<release>/`, regenerate the history from
scratch with `report_benchmark.py`, never edit or delete an archived run,
and never compare across machines — between machines you measure the
machine, not the release.

## 3. Golden frames: what they are

The golden set is one PNG per rendered frame (125 for the current project)
plus `manifest.json`, stored in `tests/render-benchmark/golden/`. It is
the *accepted* rendering of the reference project: CI renders the project
and diffs **all** frames against it, so a regression that only shows for a
few frames (a transition glitch, a keyframe off by one) cannot slip
through a spot check.

- The directory ships **empty on purpose**. No placeholder frames: a fake
  reference would either fail every render or train everyone to ignore
  the check. The first real set comes from a real render, in its own
  reviewed commit, via the procedure in section 5.
- `manifest.json` is generated by the tool, never edited by hand: per-frame
  sha256/size/dimensions, the app/render `version`, UTC `generated_at`,
  the `reason` for the update, and a `history` chain
  (`previous_manifest_sha256`) so every acceptance is auditable.
- Decide **Git LFS before the first real set lands** (125 PNGs at 1280×720
  is tens of MB). The shipped `.gitattributes` only marks PNGs binary; it
  deliberately does not enable LFS, because that is a repo-wide decision.
- Golden frames are only meaningful together with the exact render
  settings that produced them (preset/encoder/CRF, profile, fonts,
  MLT/FFmpeg versions). A golden generated with a different preset than CI
  renders with will diverge for reasons that have nothing to do with your
  PR. Record the settings in the update `--reason`/`--version`.

## 4. Comparing a render against the golden set

### Frames

```sh
python3 tests/render-benchmark/compare_frames.py rendered.mp4 \
    --golden-dir tests/render-benchmark/golden \
    --json frame-report.json
# or compare two renders directly:
python3 tests/render-benchmark/compare_frames.py rendered.mp4 reference.mp4
```

Every frame is decoded (ffmpeg → `rgb24`) and scored with four metrics —
no single one is sufficient, see `frame-diff-tolerances.md` for the
evidence: **MAE** (mean absolute error per channel, 0–255), **PSNR** (dB;
identical frames are infinite and pass), **diff %** (pixels where a channel
differs by more than `--pixel-threshold`, default 16), and **SSIM**
(ffmpeg's `ssim` filter, luma; `--no-ssim` skips it, `--require-ssim`
makes an uncomputable SSIM an error instead of a silent skip). A frame is
divergent when any enabled tolerance is exceeded. Exit codes are the CI
gate: `0` within tolerance, `1` divergence (including frame-count or
frame-size mismatch), `2` usage/IO error. `--allow-frame-count-mismatch`
compares the common prefix with a warning — for local debugging only,
never in the gate: a missing frame *is* a regression.

Tolerance profiles live in `tolerances.json` and are the intended source
of truth: `lossless` (MAE ≤ 0.10, PSNR ≥ 50, SSIM ≥ 0.999, ≤ 0.05 % over
delta 2), `lossy-ci` (the PR gate: MAE ≤ 1.0, PSNR ≥ 38, SSIM ≥ 0.98,
≤ 0.5 % over delta 16), `cross-machine` (MAE ≤ 2.5, PSNR ≥ 34,
SSIM ≥ 0.96, ≤ 2.0 %; for local/release sanity checks, not the gate).
On top of the per-frame profile: a **hard fail** (MAE > 6, PSNR < 28,
SSIM < 0.90, or > 10 % over delta 16) fails on a single frame; a **soft
budget** lets ≤ 1 % of frames fail the profile, at most 2 consecutively —
one noisy frame is tolerated, a systematic change is not. Structural
properties (frame count, dimensions, fps) have **zero** tolerance, and
there is **no temporal alignment**: a clip shifted by one frame must fail,
not be aligned away. If render time permits, gating on a lossless render
(candidate lossless vs golden PNG) is strongly preferred — it removes the
encoder from the comparison and drops the noise floor by an order of
magnitude.

> **Integration warning:** `compare_frames.py` currently takes tolerances
> as CLI flags with its own defaults (MAE 2.0, PSNR 35, diff 1.0 %,
> SSIM 0.95) and does not yet read `tolerances.json`. Until it does, CI
> must pass the `lossy-ci` values explicitly
> (`--max-mae 1.0 --min-psnr 38 --max-diff-pct 0.5 --min-ssim 0.98
> --pixel-threshold 16`), and the hard-fail/soft-budget aggregation does
> not exist yet — every divergent frame fails. See the seams section.

### Audio

Frames say nothing about the soundtrack, so the audio track gets its own
gate:

```sh
python3 tests/render-benchmark/compare_audio.py golden.mp4 rendered.mp4 \
    --json audio-report.json
```

It compares the first audio stream of each file: sample rate and channels
(exact), duration (±0.10 s), loudness/peak via ffmpeg `volumedetect`
(±1.0 / ±1.5 dB — an integrated proxy, not BS.1770 LUFS), global RMS
(±1.0 dB) and Pearson correlation (≥ 0.98), plus 100 ms windowed
correlation (≥ 0.90) and windowed RMS (±2.0 dB), each required in ≥ 95 %
of active windows. The windows are what catch local damage (a muted
half-second) that global averages hide; level and content are checked
separately, so a pure gain change fails level but keeps correlation 1.0,
and inverted polarity fails correlation while level passes. Both sides
are decoded through the same path (mono 48 kHz), so a WAV reference vs an
AAC candidate compares cleanly. Exit `0` pass, `1` regression, `2` error
without verdict. If the golden reference is the deterministic render's own
MP4/AAC, tighten with `--min-correlation 0.999
--loudness-tolerance-db 0.5`.

## 5. Updating the reference (golden frames)

Updating the golden set is the act that **accepts** a rendering change. It
is explicit, reviewed, and never done just to turn a red CI green: first
understand *why* the frames diverged (section 6), then decide the new
output is correct, then update — ideally in the same PR as the intentional
change, with the reason naming it.

```sh
# 1. Render the project with the exact CI settings and extract every frame
#    as frame_0001.png ... frame_0125.png into a scratch dir OUTSIDE golden/.
#    (benchmark.py --keep-outputs keeps the mp4; extract with ffmpeg, or use
#    the CI workflow's generate-golden artifact as the source.)

# 2. Preview: validates every PNG, shows added/removed/changed, writes nothing.
python3 tests/render-benchmark/update_golden.py update \
    --source /path/to/rendered/frames \
    --version "mcplive <version> (<git-sha>)" \
    --reason "PR #123: <what changed and why the new output is correct>" \
    --expected-frames 125 \
    --dry-run

# 3. Apply. Replacing an existing set additionally requires --force-overwrite.
python3 tests/render-benchmark/update_golden.py update \
    --source /path/to/rendered/frames \
    --version "mcplive <version> (<git-sha>)" \
    --reason "PR #123: <what changed and why the new output is correct>" \
    --expected-frames 125 \
    --force-overwrite

# 4. Verify integrity (also what CI runs before comparing):
python3 tests/render-benchmark/update_golden.py verify
```

The tool refuses, by design: missing/short/generic `--reason` (`fix`,
`update`, `test`, …), missing `--version`, overwriting without
`--force-overwrite`, running under CI (exit 3; only a manually dispatched
job may pass `--allow-ci` — CI never auto-approves itself), non-PNG or
corrupt frames (signature, chunk CRCs, truncated IDAT), mixed dimensions,
gaps in the numbering, symlinks, and a source inside the golden directory.
Identical frames are a no-op (nothing is written, not even the manifest).
The swap is staged with a backup and hash-verified; any failure restores
the previous set. Exit codes: `0` ok, `2` invalid input, `3`
overwrite/CI refused, `4` integrity failure (`verify`).

Review checklist for a golden-update PR:

- [ ] The reason names the intentional change (PR/issue) and why the new
      output is correct — not "CI was red".
- [ ] The diff is *explained*: which frames changed, and does that match
      the change? A title tweak should not move background pixels; an
      effect change should not move audio.
- [ ] Frames were rendered with the CI preset/settings and the pinned
      font, from the committed project (`gen_project.py --check` green).
- [ ] `update_golden.py verify` passes; `manifest.json` history shows the
      previous set and reason.
- [ ] If tolerances changed too, that is justified by an environment
      change (CI image / MLT / FFmpeg / FreeType / encoder settings) in
      the same PR — never a standalone edit to make CI pass.

The CI workflow also has a manual `generate-golden` dispatch mode that
uploads the rendered frames as a `golden-candidate` artifact for review.
It never commits: a human downloads, inspects, runs `update_golden.py`,
and opens the PR.

## 6. Interpreting a failure

Start from the evidence, not from the tolerances. A red job uploads an
evidence artifact (rendered mp4, all frames, diffs, JSON reports, logs,
exact dependency versions) and publishes a summary with the benchmark
table, the comparison report, and the versions. Download it before
guessing.

**First question: is it structural?** Frame count, dimensions, or fps
differ, or audio sample rate/channels/duration are off. That is never
noise — something changed the timeline, the profile, or the encoder
settings. Check the project hash and the render preset first.

**Second: how many frames, and which?**

- *All frames, roughly uniformly* → global change: colour/brightness/gamma
  path, encoder settings, MLT/FFmpeg version bump in the CI image, or a
  different preset than the golden was made with. Compare
  `evidence/versions.txt` against the previous green run before touching
  code.
- *A contiguous range* → the segment that range covers: a transition
  (check the overlap frames), one title, one overlay. The project README
  maps frame ranges to content.
- *One or two isolated frames* → possibly encoder/threading noise (the
  soft budget exists for this), but look at the diff image: a moved edge
  or a wrong `#frame#` digit is a real one-frame regression.
- *Text-shaped diffs* → font substitution or a titler/dynamictext change.
  Fix the font in the environment; do not widen tolerances.
- *Everything shifted by one frame* → timing/keyframe regression. This
  must fail; there is deliberately no alignment step to hide it.

**Third: which metric fired?** MAE/PSNR catch global level/colour shifts;
diff % catches localized hard changes (moved element, wrong frame);
SSIM catches structural damage. A frame failing only SSIM slightly on
detailed content can be codec noise; a frame failing MAE with clean SSIM
is a smooth global shift. The synthetic damage table in
`frame-diff-tolerances.md` shows which metric catches which break —
including the honest blind spot: a small, smooth, localized change (an
element at −5 % brightness/opacity) passes `lossy-ci`. Global metrics
cannot see it; closing that needs per-region masks later. Do not tighten
the global profile to chase it — that only makes the gate flaky.

**Audio failures:** level-only (correlation ≈ 1) = gain/volume/pan change;
correlation-only = content/timing/polarity change; windowed failures name
the damaged span (first bad window index × 100 ms); duration + tail
windows = truncated or extended render.

**Benchmark regressions** (time/fps/memory) are a different signal from
visual divergence: re-run on an idle machine first (shared CI runners are
noisy; the benchmark catches gross regressions and records history, it
does not do micro-optimisation), confirm same machine/scenario/project
hash, then bisect using the commit column of the history table. A
regression over the threshold (default 10 % time/fps, memory likewise)
must be named in the release notes — accepted or being fixed; a silent
⚠️ is the failure mode the publishing format exists to prevent.

**When the change is intentional:** follow section 5. When it is not: fix
the code, not the golden, not the tolerances. Recalibrating tolerances is
only for environment changes, using the burn-in procedure in
`frame-diff-tolerances.md` (report-only ≥ 20 runs or 2 weeks, measure the
worst known-good case, apply the safety factor, prove sensitivity with
deliberate mutations — clip shift, effect disabled, title moved 2 px,
wrong font — then make it a hard gate).

## 7. CI workflow

`.github/workflows/render-benchmark.yml` triggers on `pull_request` and on
push to `master`/`main` (ignoring `**.md` and `po/**`), plus manual
`workflow_dispatch` with `mode` (`compare` | `generate-golden`) and
`render_preset`. Concurrency cancels the previous run of the same PR,
never a push. Permissions are `contents: read`; the workflow never
commits.

Why Arch: the fork requires Qt ≥ 6.10, KF ≥ 6.21, MLT ≥ 7.42,
KDDockWidgets-qt6 ≥ 2.4 and OpenTimelineIO — none of which exist in the
hosted runners' apt, and building the stack per PR would take hours. The
job runs `archlinux:latest` on `ubuntu-24.04`, installs the dependency
stack with pacman (deliberately **not** Arch's `kdenlive` package, which
would mask the fork), records exact versions of Qt/KF/MLT/FFmpeg/
KDDockWidgets/OTIO into the evidence, builds and installs the fork
(ccache, `BUILD_TESTING=OFF` — this job renders, it does not run Catch2),
renders the project with the fork's own binary under `xvfb-run` with a
clean HOME/XDG, `LANG=C.UTF-8`, `TZ=UTC` and software GL, extracts **all**
frames with ffmpeg, compares them against the golden set, and always
publishes the summary + evidence artifact (14-day retention) — the
comparison runs with `continue-on-error` and a final gate step fails the
job, so evidence uploads even when frames diverge. Timeout is 150 min;
the cold build dominates it.

Two landing blockers that are not workflow bugs:

- **The `workflows` permission.** The fork has no `.github/workflows`
  today, and pushing one needs a credential with that scope (PAT with
  `workflow`, fine-grained "Workflows: write", or pasting the file via the
  web UI as the owner) plus Actions enabled in Settings. Without it the
  file cannot enter the repo at all — the same 403 that blocked the aero
  fork's Pages workflow.
- **Rolling distro.** Arch moves on its own and can change pixels without
  a guilty PR. Mitigations: versions recorded per run (diagnosis), and a
  TODO in the YAML to pin the image by digest after the first green run,
  bumping digest + golden together in a reviewed PR. The digest is not
  pinned yet because there is no green run to pin.

Also note what CI does *not* test: MLT/melt/FFmpeg/x264 come from the
distro, so the job validates the fork's code (editor + `kdenlive_render`
+ data files) on Arch's stack, not a self-built MLT. And the default
preset `MP4-H264/AAC` is lossy (crf 23), so the golden must have been
generated with the same preset and the comparison needs the perceptual
tolerance — or, preferably, the gate moves to a lossless render as
recommended in section 4.

## 8. Honest limitations

- **Nothing has rendered yet.** The project XML follows the format of
  `tests/dataset/` projects and the effect/transition XMLs, but metadata
  Kdenlive normally fills in on save is minimal; if the loader demands
  more, the fix is in `gen_project.py` + regenerate. First real render
  may also surface: a renamed Arch package, qmllint demanding more,
  first-run editor behaviour headless, and the true cold-build time
  against the 150 min timeout.
- **Tolerances are uncalibrated.** Nobody has measured the real noise
  floor. The values are justified starting points (synthetic-damage
  experiments), and the gate should run report-only through the burn-in
  in `frame-diff-tolerances.md` before it can block PRs. Until then, a
  failure is a prompt to look, not proof of regression — and a pass is
  not proof of correctness (see the −5 % blind spot).
- **Benchmark noise.** Shared runners, thermal states, and cache effects
  make small deltas meaningless. Medians of ≥ 5 repetitions with a warmup,
  same machine, same scenario; anything under ~10 % needs a quieter
  machine to call.
- **One project, one profile.** 125 frames at 720p25 cover a lot of paths
  but not: GPU/movit effects, other profiles/frame rates, proxies,
  nested sequences beyond the project's own structure, or long-timeline
  behaviour. It is a smoke alarm, not a proof. New coverage means a new
  scenario (and new golden set), not stretching this one until it is
  slow and flaky.
- **Audio loudness is a proxy.** `volumedetect` mean volume, not BS.1770
  LUFS. Fine for a regression gate; swap in `ebur128` if true LUFS is
  ever needed, without changing the interface.
- **Memory numbers are Linux-shaped.** PSS tree sampling is the
  comparable figure; other platforms get child-only `rusage`. Windows and
  macOS rendering are not covered by this CI at all (Phase 12 territory).

## 9. Integration seams to close before the first green run

The pieces were built in parallel against assumed contracts; these
mismatches are known and each is small, but the pipeline will not run
end-to-end until they are reconciled. This list is the integrator's
checklist — when an item is fixed, delete it here in the same PR.

1. **Project filename.** The generated project is
   `tests/render-benchmark/project/benchmark.kdenlive`; `benchmark.py`'s
   default is `reference-5s.kdenlive` next to the script, and the
   workflow searches for `project.kdenlive` (then any `*.kdenlive`, then
   `*.mlt`) under `tests/render-benchmark/`. Pick one canonical path and
   point all three at it. Until then, pass `--project` explicitly.
2. **Compare CLI.** The workflow's compare step calls
   `compare_frames.py --golden DIR --actual DIR --diff-dir DIR
   --report FILE.json`; the real CLI is
   `compare_frames.py rendered.mp4 --golden-dir DIR --json FILE`.
   Rewrite that one step (and decide who extracts frames: the workflow
   already does, `compare_frames.py` can also take the mp4 directly).
3. **Golden naming/manifest.** `update_golden.py` manages
   `frame_0001.png` (4 digits) + `manifest.json` in `golden/`;
   `compare_frames.py --write-golden` writes `frame_%06d.png` (6 digits)
   + `golden.json`. One naming, one manifest: golden updates go through
   `update_golden.py` only (it has the refusal logic), and the compare
   tool must read that layout. CI should run `update_golden.py verify`
   before comparing.
4. **Tolerances source.** `compare_frames.py` must consume
   `tolerances.json` profiles (including hard-fail, soft budget,
   structural checks, `frame_overrides`) instead of its current CLI
   defaults, per the contract in `frame-diff-tolerances.md`. Unknown
   keys ignored; missing profile/check is a hard error.
5. **Benchmark JSON schema.** `benchmark.py` emits
   `mcplive.render-benchmark` v1 (nested config/project/environment/
   runs/summary); `report_benchmark.py` expects its canonical
   `{release, commit, timestamp, machine, results[]}` shape with alias
   tolerance. Verify the real output feeds the reporter; if not, it is
   one adapter/`ALIASES` entry — but it must be proven with a real
   benchmark JSON, not assumed.
6. **Audio gate wiring.** `compare_audio.py` exists but nothing calls it
   yet: add it to the workflow (golden reference audio vs rendered mp4)
   and decide where the reference audio lives (the golden mp4, or a
   committed WAV next to the frames).
7. **REUSE coverage.** `tolerances.json` (and any future
   `tests/render-benchmark/**.json`) has no SPDX annotation in
   `REUSE.toml`; JSON cannot carry a comment header, so the annotation
   must be added there.
8. **First golden set + LFS decision + image digest pin**, in that order
   of dependency: decide LFS, render on the CI stack, land the golden
   set via section 5, then pin the Arch image digest and bump both
   together thereafter.
9. **Deliberate-break test PR.** The phase acceptance requires proof: a
   PR that intentionally breaks rendering (e.g. disables an effect in
   the project or shifts a clip one frame) must go red with visual
   evidence, and the same PR with the break reverted must go green.
   Keep the evidence from that run linked in the PR that closes the
   phase.
