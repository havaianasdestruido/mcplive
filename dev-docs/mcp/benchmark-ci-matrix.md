<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Phase 16 — benchmark / golden-frame CI matrix (Linux, Windows, macOS)

Design note for the render benchmark and the visual-regression CI
(PLAN.md, Phase 16): a 5-second reference project, rendered on every
PR, with **every frame** compared against golden frames, plus a
render benchmark comparable between versions. This document decides
what runs where, whether goldens are per-platform or single, and what
it costs. It is a plan, not a description of running CI.

## Honest starting point (2026-12-29)

- **Only Linux is tested.** The fork is built and exercised on Linux;
  Windows/macOS have never run this code (Phase 12 is exactly that
  work, and it has not happened). Nothing below claims otherwise.
- **There is no CI in the fork today** — no `.github/workflows/` at
  all. The existing `benchmark/` (timeline-model microbenchmark) is
  manual and explicitly not registered with CTest. So Phase 16 CI is
  greenfield: first workflow, first runner images, first caches.
- Consequence: the matrix is staged. Linux gates PRs first because it
  is the only platform whose failures we can currently interpret. A
  Windows/macOS job added before Phase 12 would fail for build and
  packaging reasons unrelated to rendering, and a permanently red
  non-blocking job teaches everyone to ignore it. Windows/macOS join
  as *informational* jobs only once they build (Phase 12), and become
  blocking only after a green streak (suggested: 2 weeks of nightly
  green) proves the signal is real.

## What runs where

Three tiers, by trigger. The expensive thing is never the 5 s render —
it is building Kdenlive + Qt/KF6/MLT/FFmpeg. Every tier assumes a
cached dependency stack (Craft or prebuilt artifacts); a cold full
build per PR is not viable on any OS (see costs).

| Job | Linux | Windows | macOS | Trigger | Blocking? |
|---|---|---|---|---|---|
| Build (cached deps) | yes | Phase 12+ | Phase 12+ | PR (Linux); nightly (others) | Linux yes; others no until green streak |
| Unit + MCP tests (`mcptest`, golden protocol) | yes | Phase 12+ | Phase 12+ | same as build | same as build |
| Golden-frame render (5 s project, all frames) | **yes — canonical** | nightly, informational | nightly, informational | PR (Linux); nightly (others) | Linux yes; others report-only |
| Render benchmark (time/fps/RAM) | yes | nightly | nightly | PR: 1 run, smoke only; nightly/release: repeated runs | never on absolute numbers (see below) |
| Encoded-output check (preset encode + `render_validate`) | yes | nightly | nightly | same as golden | Linux yes; others report-only |
| Full matrix (all three, repeated benchmark) | yes | yes | yes | release tag + manual dispatch | release gate |

Rules that keep this affordable and meaningful:

- **PRs get Linux only.** That is the platform we support today, the
  cheapest runner, and the only one whose golden diff we can act on.
  A PR that only touches Windows packaging can opt into the Windows
  job with a label; it is never required.
- **Nightly runs the full matrix** and publishes benchmark numbers
  and any golden divergence as artifacts. Nightly is where
  cross-platform drift is caught, with a day of latency — acceptable
  while those platforms are unsupported.
- **Releases run everything, repeatedly,** and those are the numbers
  published per release (Phase 16 acceptance). Release is also the
  only place a Windows/macOS golden failure blocks anything, and
  only once Phase 12 has made those platforms supported.
- `paths-ignore` for docs-only PRs; concurrency group cancels
  superseded PR runs. A render regression cannot hide in a docs PR,
  and paying for three OSes to check a typo is how CI budgets die.

## Golden frames: one canonical set, per-platform tolerance

**Decision: one canonical golden set, generated on Linux; other
platforms compare against it with a looser, separately calibrated
tolerance, and only get their own golden set if divergence turns out
to be systematic rather than noise.** Rationale:

- Three golden sets triple the review burden of every intentional
  visual change, and the update ritual ("regenerate, eyeball the
  diff, commit") is exactly the step that must stay explicit and
  reviewed (PLAN.md). One set keeps that ritual real; three sets
  invite rubber-stamping.
- But pretending frames are bit-identical across OSes is false (next
  section), so a single set with a single tight tolerance would make
  Windows/macOS permanently red. Hence: canonical set + per-platform
  threshold, calibrated from the first weeks of nightly data, stored
  in the repo next to the goldens with the data that justified it.
- Escape hatch: if a platform shows a *stable, explainable* offset
  (e.g. title text rasterizes differently everywhere, every frame,
  forever), that platform graduates to its own golden set for the
  affected frames only, with the reason written down. Divergence we
  cannot explain never gets its own golden — that would bless a bug.

Comparison mechanics, same on every OS:

- Compare **decoded frames, never the encoded file.** Encoder output
  differs across FFmpeg/x264 versions and CPU features even when the
  picture is identical; byte-comparing an MP4 tests the encoder, not
  the render. Render the golden pass to a lossless intermediate
  (PNG frame sequence or FFV1) and compare pixels perceptually
  (e.g. SSIM/PSNR plus a max-differing-pixel fraction), with the
  threshold per platform as above. The encoded preset path is
  checked separately and only structurally (streams, duration,
  resolution — what `render_validate` already does).
- Pin everything that can move pixels: MLT, FFmpeg, Qt, frei0r and
  font versions are part of the golden's identity and recorded in a
  manifest beside the frames. A dependency bump that changes pixels
  is a golden update, reviewed like one — not a surprise failure.
- Deterministic render settings for the golden pass: software
  rendering only (no GPU/OpenGL path), fixed thread count, fixed
  locale/timezone, fonts shipped in the repo (below). The benchmark
  pass is the opposite: it measures the realistic path, GPU included
  where available — which on hosted runners means effectively CPU,
  and the report must say so.

## Expected cross-platform render differences

Ranked by how much trouble they will actually cause:

1. **Fonts / title rendering — the big one.** Text rasterization goes
   through fontconfig/FreeType on Linux, DirectWrite on Windows and
   CoreText on macOS; hinting, antialiasing and even line breaking
   differ, and a missing font silently substitutes another. Titles
   are in the 5 s project on purpose, so this *will* show up.
   Mitigation: bundle the exact font files in the repo, reference
   them by path, and accept a higher tolerance on title frames
   cross-platform. This is the most likely candidate for the
   per-platform-golden escape hatch.
2. **Plugin/effect availability and versions.** MLT services, frei0r
   and movit effects differ per packaging (Craft vs distro). An
   effect missing on one OS renders as passthrough or black — a huge
   diff that is a packaging bug, not a render regression. The job
   must dump the available-service list and fail loudly on a missing
   service the project uses, before comparing frames.
3. **GPU/OpenGL effects.** Drivers and GL implementations differ;
   hosted runners have no real GPU. Excluded from the golden pass
   (software only); if the reference project wants a GL transition,
   it needs a software fallback or it lives in the benchmark pass
   only.
4. **Encoder differences.** x264/FFmpeg version and SIMD paths change
   encoded bytes and slightly change decoded pixels. Neutralized by
   comparing the lossless intermediate, above.
5. **Floating-point / SIMD / architecture.** x86-64 vs Apple-silicon
   ARM, and different vectorization, give last-bit differences in
   scaling, blur, color conversion. Invisible, but fatal to exact
   pixel equality — the reason the comparison is perceptual with a
   tolerance at all, even Linux-to-Linux across runner generations.
6. **Color management.** ICC profiles, gamma handling and YUV range
   conversions can shift whole frames by a small constant. Shows up
   as uniform low-level diff; calibrate tolerance from data, and if
   it is a constant offset on one OS, that is explainable divergence
   (escape hatch), not noise.
7. **Audio.** Resampling and mixing differ slightly per FFmpeg build;
   compare audio by correlation/level statistics with tolerance, not
   sample equality. (The existing `audiocorrelationtest` is the model.)
8. **Paths, locale, line endings.** Not pixel differences, but the
   usual reason a job fails before rendering: project files must use
   relative paths, and the harness must not parse localized output.

None of items 1–7 has been measured on Windows/macOS for this fork,
because it has never run there. The first nightly runs are
calibration experiments; thresholds written before that data exists
would be fiction, so this document deliberately does not invent
numbers for them.

## Benchmark comparability

- Hosted runners are shared, noisy and change hardware under you.
  Absolute fps from them is **not** comparable between versions,
  machines or OSes, and must never gate a PR. What is comparable:
  same runner class, same job, median of repeated runs, tracked as a
  trend with the runner image and CPU model recorded in every result.
- PR benchmark = one run, smoke purpose only (render completes, no
  order-of-magnitude blowup). Nightly/release = repeated runs
  (suggested ≥5, median + spread reported), and only a regression
  beyond the observed spread, sustained across nights, is a signal.
- Published per-release numbers should come from a fixed machine
  (self-hosted runner or a named workstation), with hosted-runner
  numbers labeled as such. Cross-OS benchmark comparisons are
  marketing, not engineering, unless the hardware is the same —
  which hosted runners never guarantee.

## Cost and time (planning estimates, not measurements)

No CI exists yet, so these are estimates to budget with, to be
replaced by real numbers after the first weeks. GitHub-hosted runner
billing historically weights Windows ≈2× and macOS ≈10× the Linux
minute (public repos get standard runners free, but minutes still
cost wall-clock and queue time; verify current billing before
relying on either). That multiplier alone justifies Linux-only PRs
and nightly-only macOS.

| Piece | Linux | Windows | macOS | Notes |
|---|---|---|---|---|
| Cold dependency build (Qt/KF6/MLT/FFmpeg via Craft) | hours | hours | hours | Never per PR. Cached/prebuilt artifact, rebuilt on dependency change only |
| Incremental app build, deps cached | ~10–25 min | ~15–35 min | ~15–35 min | Dominates every job; ccache/sccache is not optional |
| Golden render, 5 s project, lossless | <1 min render | similar | similar | Frame extraction + perceptual compare of ~150 frames (5 s @ 30 fps): ~1–3 min |
| Benchmark, repeated ×5 | ~5× render + warmup | same | same | Render is seconds; process startup and project load dominate |
| Artifacts per run | golden diff report + divergent frames only | same | same | Uploading all 150 PNGs every run is waste; upload diffs, keep full frames on failure only |

So a Linux PR job is roughly **15–30 min wall-clock**, almost all of
it building; the Phase 16 parts (render + compare + benchmark smoke)
are a few minutes of that. Nightly full matrix ≈ sum of the three
builds, parallel across OSes, so wall-clock ≈ the slowest (likely
Windows or macOS) plus queueing. If build time becomes the pain, the
fix is better caching / prebuilt dependency artifacts, not dropping
the frame comparison — the comparison is the cheap part.

Storage: 150 lossless frames at 1080p are tens of MB; goldens live in
the repo (Git LFS if they grow), diff artifacts expire with the CI
retention window. Do not commit per-run frames.

## Rollout order

1. Linux PR job: build (cached deps) + tests + golden render +
   benchmark smoke. Blocking. Calibrate Linux tolerance from real
   runs; prove the acceptance test — a PR with a deliberate render
   break fails with a visual diff report.
2. Nightly Linux repeated benchmark + trend publication.
3. After Phase 12 builds exist: Windows/macOS nightly,
   informational, service-availability check first, golden compare
   against the canonical set with calibrated tolerance.
4. Green streak → Windows/macOS blocking on release; PR-blocking
   only if a platform becomes a supported target and the budget
   (especially macOS minutes) is explicitly accepted.
5. Per-platform goldens only via the escape hatch above, per frame,
   with the explanation committed next to them.

Updating goldens is always an explicit, reviewed commit that
regenerates frames and shows the diff — never an auto-commit from CI,
on any platform.
