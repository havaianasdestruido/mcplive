<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Phase 16 acceptance — render benchmark + visual-regression CI

This is the acceptance plan for Phase 16 in `PLAN.md`. It is a checklist to
execute and record evidence against, not a claim that the phase is done.

**Status at writing: NOT accepted.** The pieces exist (see
[render-benchmark.md](render-benchmark.md) for the map), but nothing has
rendered the reference project with the real binary, `golden/` is empty on
purpose, no workflow has run on the fork, and the frame-diff tolerances are
initial and uncalibrated. Every box below starts unchecked; check a box only
with the evidence named next to it, and record the links in
[the evidence record](#evidence-record) at the end.

## What "accepted" means

`PLAN.md` states the acceptance in one line:

> CI rodando no fork, benchmark publicado por release, e um PR de teste com
> quebra proposital sendo barrado.
> (CI running on the fork, benchmark published per release, and a test PR
> with a deliberate breakage being blocked.)

That decomposes into three provable claims. Each needs its own evidence;
none of them is implied by the others, and none is proven by code existing
in the tree.

| # | Claim | Proof that counts | Does **not** count |
|---|-------|-------------------|--------------------|
| A | CI runs on the fork on every PR: renders the 5 s project and compares **all** frames against the golden set | A green workflow run on a real PR against the fork's default branch, with the evidence artifact (render, frames, compare JSON, versions) attached and the compare step showing all 125 frames checked | YAML that parses; a local dry run; a run on a different repo; a run where the compare step was skipped, `continue-on-error` without the final gate, or compared zero frames |
| B | A PR that breaks rendering is **blocked**, with visual evidence | The deliberate-breakage PR (Stage 5) showing: red required check, merge blocked by branch protection, divergent frames named in the report, and a downloadable evidence artifact with golden × actual × diff | A red X that can still be merged (check not required); a failure caused by a build error, missing file, or timeout instead of a frame diff; a breakage made by editing the golden set or the reference project instead of the render path |
| C | Benchmark numbers are published per release, comparable across releases | One real release (or release-candidate dry run, labelled as such) with ≥3 archived run JSONs from the same machine, a regenerated `benchmark-history.md`, and the Summary + Latest-per-machine tables in the release notes with the JSONs attached as assets | A single run; numbers from mixed machines compared against each other; a Markdown table with no archived JSON behind it; synthetic/example data |

Two quality bars sit underneath the literal acceptance and must not be
silently skipped, because without them A–C decay within weeks:

- **Calibration.** Tolerances start uncalibrated
  ([frame-diff-tolerances.md](frame-diff-tolerances.md)). A gross breakage
  (Stage 5) is blocked long before calibration finishes, so provisional
  acceptance of B does not wait for it — but the gate only becomes
  trustworthy after the report-only burn-in in Stage 4. Record which state
  the gate is in; do not call an uncalibrated gate "done".
- **Explicit golden updates.** Updating the reference is a reviewed act
  (`update_golden.py`, reason + version mandatory, CI refuses). Any
  acceptance run in which CI updated, auto-committed, or regenerated the
  golden set to go green invalidates the run.

## Blockers and missing pieces (known at writing)

Ordered by what stops the checklist first. Owners are whoever integrates;
several items need the repository owner specifically.

### P0 — nothing runs without these

1. **`workflows` permission.** The fork has no `.github/workflows/` and
   pushing one needs a credential with that scope (the same 403 seen on the
   aero fork). Options, in order of preference: the owner pastes
   `.github/workflows/render-benchmark.yml` through the GitHub web UI while
   logged in as owner; a fine-grained token with "Workflows: write"; a
   classic PAT with the `workflow` scope. Also confirm Actions is enabled
   on the fork (Settings → Actions → General). Until this lands, Stage 3
   cannot start. This is an owner action, not a code problem.
2. **Integration seams between the parallel pieces.** The components were
   built against assumed contracts and do not yet plug into each other
   (full list in [render-benchmark.md](render-benchmark.md) §9 and
   `tests/render-benchmark/README.md`). The ones that block acceptance:
   - project name: `tests/render-benchmark/project/benchmark.kdenlive`
     (actual) vs the `benchmark.py` default `reference-5s.kdenlive` vs the
     workflow's search for `project.kdenlive` — pick one name, fix the
     other two, and until then always pass `--project` explicitly;
   - compare CLI: the workflow calls
     `compare_frames.py --golden DIR --actual DIR --diff-dir DIR --report FILE`,
     the real CLI is `compare_frames.py rendered.mp4 --golden-dir DIR --json FILE`
     — fix the workflow step to the real CLI (and decide who generates the
     diff images `evidence_report.py` displays);
   - one golden format: `frame_%04d.png` + `manifest.json` via
     `update_golden.py` is the canonical set; `--write-golden` in
     `compare_frames.py` (which writes `frame_%06d.png` + `golden.json`)
     must not be used to populate `golden/`;
   - `compare_frames.py` does not read `tolerances.json` yet, and the
     hard-fail / soft-budget rules from the tolerances doc are not
     implemented — until they are, spell the `lossy-ci` profile out as CLI
     flags in the workflow (values in Stage 4) so the gate that runs is the
     gate that was designed;
   - benchmark JSON schema: `benchmark.py` emits schema
     `mcplive.render-benchmark` v1 (nested); `report_benchmark.py` expects
     its canonical schema with aliases. Prove the pair with one real JSON
     (Stage 6, step 1) and fix `ALIASES` if needed — do not assume;
   - `compare_audio.py` is called by nobody: wire it into the workflow and
     decide where the reference audio lives (the golden render's own AAC
     track is the natural reference);
   - `tolerances.json` (and any new JSON under `tests/render-benchmark/`)
     has no `REUSE.toml` annotation — add one.
3. **First real render.** No `melt`/`kdenlive` binary existed in the
   environment where the pieces were built, so the reference project has
   never been opened or rendered. Its XML mirrors `tests/dataset/`
   projects but carries minimal media metadata; the loader may demand
   more. Any fix goes in `gen_project.py` + regenerate (the `--check`
   catches drift), never hand-editing `benchmark.kdenlive`.
4. **Git LFS decision before the first golden set.** 125 frames at
   1280×720 PNG is tens of MB. Decide LFS-or-not *before* the first golden
   commit; retrofitting LFS onto history is the painful path. The shipped
   `.gitattributes` only marks binary/text and deliberately does not enable
   LFS.

### P1 — needed for the gate to mean something

5. **Golden frames from the real binary, in the CI environment.** Golden
   generated on a developer machine and compared in CI (or vice versa)
   bakes in font/MLT/FFmpeg differences. Generate via the workflow's
   `generate-golden` dispatch (artifact only, never commits), review, then
   commit through `update_golden.py` (Stage 2). Same preset, same profile,
   same fonts (DejaVu Sans must exist in the image; a silent font fallback
   changes title rasterisation and must fail, not be tolerated).
6. **Pin the CI image by digest** after the first green run, and bump
   digest + golden together in a reviewed PR thereafter. The Arch base is
   rolling: unpinned, it will eventually change pixels with no culprit PR.
7. **Determinism profile applied.** Per
   [render-determinism.md](render-determinism.md): one render path only
   (GUI and MCP inject different parameters — pick the one CI uses and
   generate golden through it), software rendering only (no GPU/Movit),
   pinned threads/`real_time`, `LC_ALL=C.UTF-8`, `TZ=UTC`, clean
   HOME/XDG, pinned config. The workflow already sets several of these;
   verify the rest against that document's profile before generating
   golden, because changing them afterwards invalidates the set.
8. **Required status check.** Branch protection on the default branch must
   list the render-benchmark job as required, or claim B is theatre: a red
   check nobody has to obey blocks nothing. Owner action in repo settings.
9. **Calibration burn-in** (Stage 4): ≥20 report-only runs or ~2 weeks,
   then set tolerances from the measured known-good worst case with the
   safety factors in the tolerances doc. Until then the gate may block
   gross breakage but must not be treated as calibrated.

### P2 — known limits, explicitly out of this acceptance

- Windows/macOS jobs: the fork has only ever been tested on Linux
  (Phase 12). The matrix plan is in
  [benchmark-ci-matrix.md](benchmark-ci-matrix.md); acceptance here is
  Linux-only and must be described that way.
- One project, one profile (1280×720, 25 fps), no GPU effects. Coverage
  grows later; acceptance does not claim more.
- Benchmark numbers from hosted runners are noisy and never block a PR;
  the published per-release number should come from a fixed machine
  (Stage 6). A hosted-runner number is a smoke signal, not the record.
- The known blind spot: a small, smooth, localised change (e.g. one
  element at −5% opacity) passes the global metrics. Documented in the
  tolerances doc; closing it needs per-region masks, later.

## Stage 0 — integration (before any acceptance run)

- [ ] All P0 seams above closed in one integration PR (or a short series),
      each seam deleted from the list in `render-benchmark.md` §9 in the
      same PR that closes it.
- [ ] `python3 tests/render-benchmark/selftest.py` passes **with the real
      sibling modules present** (it detects them and exercises them; a
      broken sibling fails loudly). Expect more checks than the standalone
      27. This is the mini-acceptance of the infrastructure itself:
      identical passes, deliberate breakage is detected.
- [ ] `python3 tests/render-benchmark/project/gen_project.py --check`
      passes (deterministic regeneration, 125 frames @ 25 fps, inventory
      of services).
- [ ] LFS decision recorded (either way) before Stage 2.

## Stage 1 — local sanity without a build

These need only Python 3 + ffmpeg/ffprobe and prove the tooling contracts
before spending a CI build:

```sh
python3 tests/render-benchmark/selftest.py
python3 tests/render-benchmark/project/gen_project.py --check
python3 tests/render-benchmark/update_golden.py verify   # empty set: OK with warning
python3 tests/render-benchmark/benchmark.py \
    --project tests/render-benchmark/project/benchmark.kdenlive \
    --kdenlive-bin build/bin/kdenlive --dry-run          # plan only, renders nothing
```

- [ ] All four exit 0. (The dry run warns instead of failing if the binary
      does not exist yet — that is expected pre-build.)

## Stage 2 — first real render and the golden set

Run where the real binary exists — ideally the CI image itself via the
workflow's manual dispatch, so golden and gate share an environment:

```sh
# GitHub → Actions → render-benchmark → Run workflow → mode: generate-golden
# Download the golden-candidate artifact; review the frames by eye
# (all five tracks present, titles legible, no missing-media placeholders).
```

Or locally, with a build of the fork (render from the project directory —
media paths are relative):

```sh
cd tests/render-benchmark/project
xvfb-run ../../../build/bin/kdenlive --render benchmark.kdenlive /tmp/render.mp4
cd ../../..
ffmpeg -i /tmp/render.mp4 -fps_mode passthrough /tmp/frames/frame_%04d.png
```

Then install the set through the guarded path — never by copying PNGs into
`golden/` by hand, and never via `compare_frames.py --write-golden`:

```sh
python3 tests/render-benchmark/update_golden.py update \
    --source /tmp/frames --expected-frames 125 \
    --reason "initial golden set from first real render of the 5s reference project" \
    --version "mcplive <version> (<short-sha>)" --dry-run
# review the diff it prints, then re-run without --dry-run
python3 tests/render-benchmark/update_golden.py verify
```

- [ ] Render completes; output probes as 1280×720, 25 fps, 125 frames,
      with an audio stream; a human has watched it / eyeballed frames from
      each second (transitions, PiP overlay, titles, `dynamictext`).
- [ ] `verify` passes; `golden/manifest.json` records version, reason,
      frame count, dimensions, and per-frame hashes.
- [ ] Golden set committed in its own reviewed PR (frames + manifest,
      nothing else), with the LFS decision from Stage 0 applied.
- [ ] Reference audio for `compare_audio.py` decided and stored (golden
      render file or extracted track), if audio gating is in scope for the
      first gate; if deferred, say so in the PR instead of leaving it
      implied.

## Stage 3 — CI green on the fork (claim A)

Prerequisite: P0 item 1 (workflows permission + Actions enabled) and
Stage 2 merged.

- [ ] `.github/workflows/render-benchmark.yml` landed on the default
      branch through a credential with the `workflows` scope.
- [ ] Open a trivial, real PR (e.g. a comment fix in `src/`) and let the
      workflow run end to end: deps → build of the fork (not the distro
      `kdenlive` package) → render → extract all frames →
      `update_golden.py verify` → frame compare → audio compare →
      evidence artifact + job summary.
- [ ] The compare step reports **125/125 frames** compared and passing
      under the spelled-out `lossy-ci` profile:

      ```sh
      python3 tests/render-benchmark/compare_frames.py rendered.mp4 \
          --golden-dir tests/render-benchmark/golden \
          --max-mae 1.0 --min-psnr 38 --max-diff-pct 0.5 \
          --pixel-threshold 16 --min-ssim 0.98 \
          --json frame-report.json
      python3 tests/render-benchmark/compare_audio.py golden.mp4 rendered.mp4 \
          --json audio-report.json
      ```

- [ ] Evidence artifact downloaded and inspected once by a human: render,
      frames, `frame-report.json`, `versions.txt`, benchmark JSON. The
      versions file is what makes a future red run diagnosable.
- [ ] Negative control: a docs-only PR either skips the job by path filter
      (by design: `**.md`/`po/**` are ignored) or passes it — confirm the
      behaviour is the intended one and that a *code* PR cannot skip it.
- [ ] Record wall-clock time of the job. If a cold build makes the job
      unusable (>~45 min), that is a finding to fix (cache, larger runner)
      before making the check required — a gate people bypass is worse
      than no gate.
- [ ] Pin the container image by digest now that a green run exists
      (P1 item 6), in its own PR, and confirm the next run is still green.

## Stage 4 — calibration burn-in (gate becomes trustworthy)

Per [frame-diff-tolerances.md](frame-diff-tolerances.md):

- [ ] Run the compare in report-only mode (gate step non-blocking) for
      ≥20 runs or ~2 weeks of normal PR traffic, whichever gives the
      better sample; keep every `frame-report.json`.
- [ ] From the known-good runs, take the worst observed value per metric
      and set the profile with the documented safety factors
      (3–5× on MAE/diff-%, −3 to −6 dB on PSNR, SSIM `1 − 5×(1 − worst)`).
      Update `tolerances.json` (`calibration.status` leaves
      `initial-uncalibrated`) and the workflow flags in the same reviewed
      PR, with the data summarised in the PR description.
- [ ] Sensitivity check: the mutation ladder in Stage 5 (gross → subtle)
      still fails at the calibrated thresholds for every rung that is
      supposed to fail; the documented −5%-opacity blind spot is the only
      accepted pass.
- [ ] Flip the gate to blocking and make the check **required** in branch
      protection (P1 item 8). From here, a red render check blocks merge.

If acceptance must be declared before burn-in finishes, declare it as
*provisional* (claims A + B-gross + C proven, calibration pending) and keep
this stage open. Do not quietly drop it.

## Stage 5 — deliberate-breakage PR (claim B)

This is the centrepiece proof. The breakage must be in the render path,
obvious to a human, impossible to attribute to environment noise, and
trivially revertible. It must never merge.

**The breakage.** Pick one, in order of preference:

1. **Invert an effect's behaviour** — e.g. temporarily make the `invert`
   effect (used in the reference project) a no-op, or swap its channel
   math, in the effect definition/code the fork ships. Every frame that
   uses it diverges grossly; frames that don't, don't — which also proves
   the report localises damage instead of failing everything.
2. **Shift timing** — offset one track/clip handling by a few frames.
   Proves there is no silent temporal alignment papering over regressions.
3. **Break audio only** — e.g. halve output gain. Proves the audio gate
   fires independently of the frame gate (only if audio wiring landed).

Do **not** break it by editing `benchmark.kdenlive`, the media, the golden
set, or the tolerances: that proves the compare notices *input* changes,
which nobody doubted, and teaches nothing about render regressions.

**Procedure:**

```sh
git checkout -b acceptance/deliberate-breakage-DO-NOT-MERGE
# apply the one-commit breakage; commit message says exactly what and why:
git commit -am "ACCEPTANCE TEST, DO NOT MERGE: break invert effect to prove CI gate"
git push -u origin acceptance/deliberate-breakage-DO-NOT-MERGE
# open the PR against the default branch, title prefixed [DO NOT MERGE]
```

- [ ] Workflow runs and the compare step fails with exit 1 (divergence),
      not exit 2 (usage/IO error) and not a build failure.
- [ ] Job summary / PR-visible report names the divergent frames and the
      metrics that fired; the evidence artifact contains golden × actual ×
      diff for the worst frames (via `evidence_report.py` HTML and/or the
      raw frames + `frame-report.json`).
- [ ] With the check required (Stage 4), the PR shows merge **blocked**
      by the failing required check. Screenshot or quote the exact
      GitHub wording in the evidence record — "it went red" alone does
      not prove "barrado".
- [ ] Revert the breakage commit on the same branch and push again: the
      same PR goes green. This pair (red with break, green without, same
      branch, same golden) is the actual proof; a single red run could be
      flake or environment.
- [ ] Close the PR unmerged and delete the branch. Link the closed PR in
      the evidence record; it stays as the permanent exhibit.
- [ ] Optional but valuable — sensitivity ladder: repeat with subtler
      mutations (clip shifted 1 frame, title moved 2 px, wrong font,
      effect disabled) and record which rungs the calibrated gate catches.
      Any rung that passes unexpectedly goes into the tolerances doc as a
      known blind spot or a calibration fix, not into a drawer.

**Failure triage if the breakage PR goes green:** that is the acceptance
failing, and it is the most valuable outcome this stage can produce. Check,
in order: compare step actually ran and compared 125 frames; golden set is
the one from Stage 2 (`verify` in the log); thresholds in the workflow are
the profile values, not disabled (`inf`/`-inf`); the breakage is in code
the CI build actually compiled (not shadowed by a distro package); the
reference project really exercises the broken path. Fix, then rerun the
whole stage. Do not weaken the breakage until it passes.

## Stage 6 — benchmark published per release (claim C)

Format and rules live in
[benchmark-publishing.md](benchmark-publishing.md); this stage proves the
pipeline once, end to end, with real numbers.

1. **Schema proof first.** One real run, then feed its JSON to the
   reporter before doing the full set:

   ```sh
   python3 tests/render-benchmark/benchmark.py \
       --project tests/render-benchmark/project/benchmark.kdenlive \
       --kdenlive-bin build/bin/kdenlive \
       -n 5 --warmup 1 --label "<release-or-sha>" \
       --json-out /tmp/render-benchmark.json
   python3 tests/render-benchmark/report_benchmark.py /tmp/render-benchmark.json
   ```

   - [ ] Reporter parses the real schema (fix `ALIASES` if not) and the
         numbers it prints match the runner's own summary (median wall
         time, effective fps, peak memory, project hash).
2. **The release set.** On one fixed machine (named stably, e.g.
   `ci-linux-x64` for a runner class or the actual workstation name —
   never an ephemeral hostname), ≥3 runs of the command above per release,
   machine otherwise idle. Same project hash across runs and releases, or
   the scenario name changes (a changed project is a new scenario, not a
   faster/slower release).
3. **Archive and publish** exactly per the publishing doc:

   ```sh
   mkdir -p tests/render-benchmark/results/<release>
   cp run-*.json tests/render-benchmark/results/<release>/
   python3 tests/render-benchmark/report_benchmark.py \
       tests/render-benchmark/results/ \
       -o dev-docs/mcp/benchmark-history.md
   ```

   - [ ] JSONs + regenerated `benchmark-history.md` committed together in
         the release PR; history regenerated from scratch, never
         hand-appended; archived JSONs never edited afterwards.
   - [ ] GitHub Release notes carry the Summary + Latest-per-machine
         tables and the release's JSONs as assets.
   - [ ] Any ⚠️ regression flag (>10% slower / fps drop / memory growth vs
         the previous release on the same machine) is named in the notes
         as accepted-with-reason or being fixed. A silent ⚠️ is the
         failure mode this format exists to prevent; `--fail-on-regression`
         is available if a hard gate is wanted later, but the number never
         blocks a PR (runner noise).
4. - [ ] Second release (or a labelled dry run against the previous tag)
      proves the *comparison* path: deltas computed against the previous
      release on the same machine only, medians over runs, no
      cross-machine ranking. One release proves publishing; two prove
      comparability, which is the point.

## Evidence record

Fill this in as stages complete (in the PR that declares acceptance, or a
follow-up doc PR). Links, not recollections.

| Item | Evidence (link / SHA / run id) | Date |
|------|--------------------------------|------|
| Integration PR(s) closing the seams | | |
| LFS decision | | |
| Golden set PR (manifest version + reason) | | |
| First green CI run on a PR (claim A) | | |
| Image pinned by digest (PR) | | |
| Calibration data + tolerances PR | | |
| Required check enabled (settings, by whom) | | |
| Deliberate-breakage PR — red run (claim B) | | |
| Same PR — green after revert | | |
| Merge-blocked wording/screenshot | | |
| First release benchmark (JSONs + history + notes) (claim C) | | |
| Second release / dry-run comparison | | |

Acceptance is declared when claims A, B, and C each have their row filled
and Stage 4 is either complete or explicitly carried as provisional with
an owner and a date. Then, and only then, tick the Phase 16 boxes in
`PLAN.md` — in the same PR that fills this table, so the plan and the
evidence land together.

## What remains after acceptance (not blockers, do not forget)

- Windows/macOS matrix stages ([benchmark-ci-matrix.md](benchmark-ci-matrix.md)),
  gated on Phase 12; golden stays Linux-canonical with per-platform
  tolerances calibrated from nightly data.
- `compare_frames.py` consuming `tolerances.json` directly, plus hard-fail
  / soft-budget rules, replacing the spelled-out workflow flags.
- Lossless gate profile (candidate lossless × golden PNG) if render time
  allows — it removes the encoder from the comparison and drops the noise
  floor by an order of magnitude.
- Per-region masks for the small-localised-change blind spot; LUFS
  (`ebur128`) if the loudness proxy ever proves too coarse.
- More reference projects/profiles (GPU/Movit path, other fps/resolution)
  once the first gate has survived a few releases without flake.
