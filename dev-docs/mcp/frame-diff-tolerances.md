<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Phase 16 — frame-diff tolerances for the golden-frame CI

The Phase 16 CI renders the 5-second reference project on every PR and
compares **every frame** against versioned golden frames (PLAN.md,
Fase 16). This document defines how different a frame is allowed to be
before the CI calls it a rendering regression, why that allowance has to
exist, and how to recalibrate it with real data. The machine-readable
values live in `tests/render-benchmark/tolerances.json` and are consumed
by `compare_frames.py`.

**Status of the numbers: initial and uncalibrated.** Nobody has measured
the render noise floor of this project yet. The values below are
justified starting points, chosen so that known classes of real breakage
fail and known classes of harmless noise pass (see the sanity table).
They must be replaced by measured values during a report-only burn-in
before the check becomes a hard PR gate — see
[Recalibrating](#recalibrating-with-real-data). Do not present them as
proven.

## Why a render is not bit-exact between machines

Comparing file hashes, or demanding pixel-identical frames, will fail
for reasons that have nothing to do with a regression:

- **Lossy encoder.** x264/x265/VPx rate control is not a pure function
  of the input frames. Threading (`--threads`, sliced threads, frame
  threading with lookahead) changes motion search and rate-control
  decisions; encoder version, preset, and the SIMD code paths selected
  by CPU dispatch (AVX2 vs. SSE vs. NEON) change rounding. Two encodes
  of the *same* frames on different machines routinely differ in most
  pixels by a few 8-bit steps. Container metadata and timestamps make
  even the file bytes differ when the pixels do not.
- **Threading in the render pipeline.** MLT renders with multiple
  threads (`real_time` / consumer threading); effect chains that
  accumulate in floating point can sum in a different order depending
  on how work is split, producing ±1 differences that then get
  amplified or smeared by the encoder. Frame threading can also change
  which frames an effect with temporal state (noise reduction, motion
  blur) sees as neighbours if it is misconfigured.
- **GPU effects.** Movit/OpenGL effects compute in shader floating
  point whose precision, rounding, and dithering are driver- and
  GPU-dependent. The same effect on an Intel iGPU, an NVIDIA card, and
  a software rasterizer (llvmpipe, what CI usually gets) produces
  visibly identical but numerically different frames, typically ±1–2
  per channel over large areas.
- **Fonts.** Titles and subtitles are rasterized by FreeType through
  fontconfig. A different font version, a substituted family (the
  classic "Sans Serif" resolving to DejaVu on one machine and
  Liberation Sans on another), a different hinting mode, or subpixel
  rendering settings move glyph edges by a pixel and change edge
  antialiasing. The differences are large per pixel but confined to
  glyph outlines. A *missing* font is an environment bug, not noise —
  see the rule below.
- **Color conversion and scaling.** RGB↔YUV conversion (BT.601 vs.
  BT.709 matrix, limited vs. full range, chroma siting), swscale
  version and flags, and dithering when going from float/10-bit
  intermediates to 8-bit all shift values by ±1 in patterns that
  depend on the library build.
- **Plugin versions.** frei0r, lilv/LV2, and MLT service versions in
  the CI image vs. a developer machine change effect math in the last
  bits.
- **Nondeterministic effects.** Noise/grain, particles, and anything
  seeded from the wall clock or an unseeded RNG differ run to run on
  the *same* machine. These must be seeded or excluded from the
  reference project; no tolerance can distinguish "random grain moved"
  from a regression, and widening tolerances to absorb them blinds the
  gate.

The conclusion is not "accept anything": it is that the comparison has
to be perceptual with a measured noise floor, and the environment has
to be pinned so the noise floor stays small (next sections).

## What the existing tests do (and why none of it transfers directly)

There is no image-diff, PSNR, or SSIM comparison anywhere in the tree
today. What exists:

- `tests/colorscopestest.cpp` compares scope images with exact
  `CHECK(rgbScope == bgrScope)` — same process, synthetic input,
  deterministic code path.
- `tests/cachetest.cpp` ("Thumbnail pixels outlive the MLT frame")
  checks exact pixel values of a synthetic 4×2 image.
- Scalar float comparisons use Catch2 `Approx` with its default
  epsilon (`tests/titlertest.cpp`) or `qFuzzyCompare`
  (`tests/markertest.cpp`) — relative-epsilon equality for single
  numbers, not images.
- The MCP golden harness (`tests/mcp/harness.py`) matches JSON by
  subset with exact scalars — right for protocol shapes, meaningless
  for pixels.
- `benchmark/compare.py` compares timing medians and prints speedups;
  it has no pass/fail threshold at all.

So exact equality is the house style only where the computation is
in-process and deterministic. A rendered, encoded frame is neither,
which is why this document introduces a new mechanism instead of
extending an old one. The one convention worth keeping from
`benchmark/compare.py`: Python 3 standard library only, no new
dependencies for the comparison tooling.

## Metrics: use all four, because each catches a different failure

A frame passes only if **all** per-frame checks pass (logical AND).
No single metric is sufficient — the sanity table below shows real
breakage classes that each metric individually misses.

| Metric | Definition (pinned) | Catches | Misses |
|---|---|---|---|
| MAE | Mean absolute error per channel over R,G,B, 8-bit units | Global shifts: color/brightness/gamma regressions, wrong range conversion | Small localized damage (a shifted title barely moves the mean) |
| PSNR | `20·log10(255/RMSE)`, MSE over R,G,B; identical frames = ∞ | Edge displacement (1 px shift), blur/sharpen changes, localized high-contrast damage | Smooth low-amplitude bias spread everywhere can hide at moderate PSNR |
| SSIM | Luma SSIM, ffmpeg `ssim` filter, Y component | Structural damage: missing/moved elements, wrong composition, heavy artifacts | Uniform color/brightness shifts (SSIM is largely luminance/contrast-normalized) |
| % pixels over delta | Share of pixels with `max(|dR|,|dG|,|dB|) > pixel_delta_threshold` | Localized damage area: glyph changes, a wrong element, a hole | Low-amplitude damage below the delta threshold, however widespread |

Implementation pinning matters as much as the thresholds: SSIM values
from ffmpeg, scikit-image, and a hand-rolled implementation differ in
the second decimal. The reference implementation is the **ffmpeg
`ssim`/`psnr` filters** (already a project dependency, no new Python
packages), luma component for SSIM, and MAE/%-over-delta computed from
decoded `rgb24` frames. Changing the metric implementation invalidates
the calibration and requires recalibrating, exactly like changing the
encoder.

Frames are compared **decoded, at native resolution, frame by frame by
index** — no temporal alignment search. A clip that moved by one frame
*is* a regression and must fail, not be aligned away. Structural
properties have **no tolerance**: frame count, width, height, and fps
must match exactly (`structural` in the JSON).

### Sanity check of the metric set (synthetic, not calibration)

Measured on a synthetic 1280×720 frame (gradient, two color blocks,
title-like bars) with known damage applied. This validates that the
metric *combination* separates noise from breakage; it does not
calibrate the thresholds for real renders.

| Case | MAE | PSNR (dB) | % pixels > 16 |
|---|---:|---:|---:|
| Identical | 0.00 | ∞ | 0.00 |
| Every channel ±1 (GPU/dither noise) | 0.98 | 48.2 | 0.00 |
| Gaussian noise σ=1 | 0.79 | 48.2 | 0.00 |
| Gaussian noise σ=2 | 1.57 | 42.2 | 0.00 |
| Gaussian noise σ=4 | 3.14 | 36.2 | 0.02 |
| Whole frame shifted 1 px | 0.32 | 33.0 | 0.27 |
| Title shifted 2 px | 0.23 | 33.7 | 0.22 |
| One element −5% brightness/opacity | 0.46 | 42.9 | 0.00 |
| Red channel +3% (color regression) | 1.17 | 40.8 | 0.00 |
| Title font substituted | 2.43 | 26.3 | 4.58 |

Reading: MAE alone would pass a 1 px shift of the whole frame; PSNR
catches it. %-over-delta alone would pass a global color regression;
MAE catches it. Font substitution fails everything, as it should. The
honest blind spot is the −5% single-element change: it passes the
default profile below. Global metrics cannot see small, smooth,
localized changes; closing that hole needs region masks or per-element
checks later, and pretending otherwise by tightening global thresholds
would just make the gate flaky. It is recorded here so the limitation
is a decision, not a surprise.

## Profiles and initial values

`tests/render-benchmark/tolerances.json` defines three profiles.
`compare_frames.py` selects one (`--profile`, default from
`default_profile` in the JSON) and applies, per frame, the AND of the
four checks; then the aggregate and hard-fail rules.

| Check (per frame) | `lossless` | `lossy-ci` (default) | `cross-machine` |
|---|---:|---:|---:|
| `pixel_delta_threshold` | 2 | 16 | 16 |
| `max_pct_pixels_over_delta` | 0.05 % | 0.5 % | 2.0 % |
| `max_mae` | 0.10 | 1.0 | 2.5 |
| `min_psnr_db` | 50 | 38 | 34 |
| `min_ssim` | 0.999 | 0.98 | 0.96 |

- **`lossless`** — golden and candidate both lossless (PNG sequence,
  rawvideo, FFV1, x264 `-crf 0`), CPU effects, pinned image and fonts.
  Near bit-exact is achievable in this configuration, so the profile is
  deliberately strict: it exists to catch almost everything, including
  ±1-everywhere changes (MAE ≈ 1) that the other profiles absorb. If
  GPU effects are enabled, this profile is the wrong choice — use
  `cross-machine` or disable GPU effects in the reference render.
  Preferred setup for the PR gate if render time allows: render the
  candidate losslessly and store golden frames as PNG. That removes
  the encoder from the comparison entirely and shrinks the noise floor
  by an order of magnitude; the lossy product encode is then covered
  by `render_validate`-style checks, not by pixel comparison.
- **`lossy-ci`** — the default when the candidate goes through the
  pinned lossy encoder (same CI image, encoder version, preset, CRF,
  thread count as the golden). Justification: encoder/threading noise
  between two encodes of near-identical frames is equivalent to
  roughly σ≈1–2 noise (MAE ≲ 1, PSNR ≳ 42 in the sanity table), so
  MAE ≤ 1.0 / PSNR ≥ 38 / SSIM ≥ 0.98 sits above that noise with
  headroom, while a 1 px shift (PSNR ≈ 33), a moved title
  (PSNR ≈ 34), and font substitution (everything) still fail.
  %-over-16 ≤ 0.5 % allows glyph-edge antialiasing differences on
  titles without allowing a substituted font (≈ 4.6 %).
- **`cross-machine`** — golden and candidate from different
  machines/GPUs/encoder builds/font stacks: local runs and release
  sanity checks, **not** the PR gate. Still tight enough that font
  substitution and a 1 px shift fail. If a local run fails only here,
  the answer is to check the environment (fonts first), not to widen
  the profile.

Aggregate and hard-fail rules (same for all profiles, in the JSON):

- **Hard fail:** any single frame with MAE > 6, PSNR < 28 dB,
  SSIM < 0.90, or > 10 % of pixels over delta 16 fails the run
  outright (`max_hard_failing_frames: 0`). That magnitude means wrong
  frame, black frame, missing element — never noise.
- **Soft fail budget:** at most 1 % of frames may fail the per-frame
  checks (`max_soft_failing_frame_fraction: 0.01`), and at most 2 of
  them consecutively (`max_consecutive_soft_failing_frames: 2`). For
  the 5 s reference at 30 fps (150 frames) that tolerates one isolated
  noisy frame — typically a transition frame where encoder decisions
  diverge — while a systematic change (every frame slightly wrong, or
  a whole segment wrong) fails. Isolated soft-failing frames are
  always listed in the report even when the run passes; a frame that
  soft-fails in run after run is a signal, not noise.
- **Structural mismatch** (frame count, dimensions, fps) always fails,
  before any metric is computed.

## Shrink the noise floor before touching tolerances

Every tolerance widening is sensitivity permanently lost. Pin first:

1. CI image by digest; MLT, ffmpeg, frei0r, FreeType versions recorded
   in the run report.
2. Encoder fully specified: codec, preset, CRF/bitrate, GOP/keyint,
   thread count (fixed number, not "auto" — thread count changes
   output), profile/level, pixel format, color metadata
   (matrix/range/primaries written explicitly).
3. Golden frames stored losslessly (PNG), extracted from a lossless
   render; candidate compared decoded. Never compare two lossy files
   byte-wise or re-encode the golden to compare.
4. Fonts: the reference project uses a font file versioned in the repo
   (or installed by the pinned image) and referenced so fontconfig
   cannot substitute silently; the run report lists the resolved font
   files. Font substitution failing the gate is correct behavior.
5. GPU effects off for the gate render (software path), or the GPU/
   driver pinned and `cross-machine` expectations accepted. Do not mix:
   golden from GPU, candidate from llvmpipe.
6. Deterministic reference project: seeded noise/particles, no
   wall-clock-dependent effects, no network media.
7. Same-machine repeatability check: rendering twice in the same
   environment should be pixel-identical in the lossless path. If it
   is not, find the nondeterminism — do not absorb it into tolerances.

## Recalibrating with real data

1. **Burn-in, report-only.** For the first runs (suggested: at least
   20 CI runs or two weeks, whichever is longer), `compare_frames.py`
   reports metrics per frame but does not fail the PR. Collect the
   per-frame metric distributions across runs, runner types, and at
   least one known-good version bump.
2. **Measure the noise floor.** For each metric, take the worst
   observed values over known-good runs (max MAE, min PSNR, min SSIM,
   max %-over-delta), per frame and overall. Transition/cut frames
   will dominate; that is expected and is what
   `frame_overrides` in the JSON is for (a partial per-frame profile
   merged over the selected profile, keyed by frame index as a string)
   if a specific frame is legitimately noisier — prefer an override
   for one frame over widening the profile for all 150.
3. **Set thresholds with a safety factor, not at the observed edge.**
   Suggested: `max_mae` and `max_pct_pixels_over_delta` at 3–5× the
   observed worst case; `min_psnr_db` 3–6 dB below the observed worst;
   `min_ssim` at `1 − 5×(1 − observed worst)`. Keep a floor of sanity:
   if the measured noise demands looser values than the
   `cross-machine` profile for the pinned CI, the environment is not
   actually pinned — fix that instead.
4. **Prove sensitivity with mutations.** Before enabling the hard gate,
   verify that deliberate breakages fail: shift a clip by one frame,
   disable an effect, move a title by 2 px, change an opacity by 10 %,
   swap a color channel, render with the wrong font. Any mutation that
   passes is either fixed by tightening or written down here as an
   accepted blind spot (like the −5 % single-element case above). The
   Phase 16 acceptance test — a PR with a deliberate breakage being
   blocked — is one of these mutations, kept as a fixture.
5. **Record the calibration** in the `calibration` block of
   `tolerances.json` (`status: "calibrated"`, date, what it was
   calibrated against: CI image digest, encoder settings, number of
   runs) and update this document's status line.
6. **Recalibrate on environment change.** New CI image, MLT/ffmpeg/
   FreeType bump, encoder settings change, or reference-project change
   all invalidate the numbers: repeat from step 1 (a shorter burn-in is
   fine if the change is small and the mutation suite still fails as
   expected). Changing tolerances is a reviewed change in the same PR
   that changes the environment or the golden frames — never a
   drive-by edit to make a red CI green. A red gate means "rendering
   changed"; the fix is to fix the regression or to update golden
   frames + tolerances explicitly with visual evidence in the PR,
   which is exactly the Phase 16 rule that updating the reference is
   an explicit, reviewed act.

## Contract for `compare_frames.py`

- Reads `tests/render-benchmark/tolerances.json`; unknown keys are
  ignored, a missing profile or missing required check is a hard error
  (exit non-zero with a message naming the key), never a silent default.
- `--profile` selects the profile; default is `default_profile`.
- Per frame: compute the four metrics as defined above; a frame
  soft-fails if any per-frame check fails, hard-fails if any
  `hard_fail` check fails. Identical frames (PSNR ∞, SSIM 1, MAE 0)
  pass everything.
- `frame_overrides["<index>"]` merges over the selected profile's
  `per_frame` for that frame only.
- Run verdict: fail if structural checks fail, or hard-failing frames
  exceed `max_hard_failing_frames`, or soft-failing fraction exceeds
  `max_soft_failing_frame_fraction`, or consecutive soft failures
  exceed `max_consecutive_soft_failing_frames`. (Exceeds = strictly
  greater; exactly at the budget passes.)
- Report (human and JSON): profile used, environment versions, per-frame
  metrics for every failing frame plus the worst 10 passing frames,
  diff images for failing frames, and the aggregate verdict with the
  rule that decided it. A bare "FAIL" without the frames and numbers
  is not actionable and does not meet the Phase 16 requirement of
  visual evidence.
- Audio is out of scope for this comparison; it needs its own
  loudness/correlation check and must not be silently implied by a
  passing frame diff.
