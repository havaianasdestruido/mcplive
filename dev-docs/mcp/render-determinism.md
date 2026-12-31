<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Render determinism — audit for Phase 16 golden frames

Phase 16 (`PLAN.md`) adds a 5-second reference project, a render
benchmark, and CI that renders the project on every PR and compares
**all frames** against golden reference frames. That only works if the
same project renders the same pixels every time. Today it does not —
not because of one bug, but because the render pipeline inherits
thread counts, GPU state, fonts, locale, user config, absolute paths
and wall-clock timestamps from wherever it happens to run.

This document audits every source of non-determinism found in the
current code, says whether it can change pixels, audio, container
bytes or only the intermediate project XML, and gives a concrete
mitigation for each in the golden-frames context. It ends with a
pinned "golden profile" (consumer params + environment + preflight
checks) that CI can adopt as-is, and a short list of code follow-ups
that would make determinism a property of the tool instead of the
harness.

Scope note: benchmark and golden frames want opposite things. The
benchmark should render the way a user would (all threads, GPU if
available) and report time/fps/memory. Golden frames should render
the way a metrology lab would (one thread, software only, pinned
everything) and report pixel differences. Never share reference
frames or a config between the two; §6 keeps them separate.

## 1. The pipeline being audited

There are two entry points, and they do **not** produce the same
consumer parameters for the same project and preset:

- **GUI**: `RenderWidget::refreshParams()`
  (`src/dialogs/renderwidget.cpp`) starts from the preset params and
  then injects, from user settings and widget state: `channels`
  (project audio channels), `glsl.=1` if Movit GPU acceleration is
  on, `scale`/`color_range=pc` if those boxes are checked,
  `real_time=-<processingthreads>` (default 4, or `-1` if parallel
  processing is off), `threads=<encodethreads>` (default 0 = let
  FFmpeg decide) unless the preset already sets it, project metadata
  (`meta.attr.*`) if "export metadata" is checked, and a
  `meta.attr.TIMECODE.markup` if the sequence has a timecode offset.
- **MCP**: `renderStart()` (`src/mcp/tools/render_tools.cpp`) uses the
  preset params verbatim, or a small built-in format table
  (`mp4`/`mkv`/`webm`/`mov`/`mp3`/`wav`), plus caller `params`
  overrides validated against a whitelist. It injects **none** of the
  GUI's settings-derived params: no `real_time`, no `threads`, no
  `glsl.`, no `channels`, no metadata, no `color_range`.

Both then converge: `RenderRequest::process()`
(`src/render/renderrequest.cpp`) serializes the project to a
temporary `.mlt` snapshot (`kdenlive-XXXXXX.mlt` in `QDir::temp()`),
adds a `<consumer mlt_service="avformat">` element carrying
`rescale`/`deinterlacer` from `KdenliveSettings` plus the params
above and an absolute `target`, and spawns `kdenlive_render delivery
<melt> <snapshot>`; `RenderJob` (`renderer/renderjob.cpp`) in turn
spawns `melt -progress2 <snapshot>`, and MLT's avformat consumer
drives libavformat/libavcodec (FFmpeg) to encode.

Consequences that frame the whole audit:

1. Anything not pinned in the consumer params is decided by MLT,
   FFmpeg, the OS, or the user's config file — all of which differ
   between a developer machine, a GitHub runner, and next month's
   runner image.
2. A golden render produced through the GUI and one produced through
   MCP (or `melt` directly on the `.kdenlive` file) are **different
   renders** even from the same project. CI must pick one entry
   point — the MCP `render` tool, since Phase 16 is about proving
   the fork — and produce the reference frames through exactly that
   path.
3. The output file's bytes are the wrong thing to compare (§3.6).
   Compare decoded frames and decoded audio; treat the container as
   transport.

## 2. Summary table

Severity is for golden frames specifically: **P** = can change
decoded pixels/audio, **C** = changes container bytes/metadata only,
**X** = changes the snapshot/project XML only (breaks snapshot
diffing and caching, not pixels — unless noted).

| # | Source | Hits | Where it enters | Mitigation (§) |
|---|--------|------|-----------------|----------------|
| D1 | Encoder thread count (`threads` unset → FFmpeg auto = core count) | P (bitstream → pixels after lossy decode) | MCP path sets no `threads`; GUI sets `encodethreads` (default 0=auto) | Pin `threads=1` |
| D2 | MLT processing threads (`real_time` unset) | P | MCP sets no `real_time`; GUI sets `-processingthreads` | Pin `real_time=-1` |
| D3 | Movit GPU effects (`glsl.`, `gpu_accel`) | P | GUI-only injection; driver/vendor float math | GPU off, no `glsl.`, software GL |
| D4 | Hardware decode/encode (`MLT_AVFORMAT_HWACCEL`, vaapi/nvenc/amf presets) | P | Settings → env in both paths; preset choice | Empty hwDecoding, software codecs only |
| D5 | Fonts: title (Qt), dynamic text (Pango), subtitles (libass) | P | Family name only in project; substitution via fontconfig/Qt | Vendor pinned fonts, private fontconfig, verify no substitution |
| D6 | Container timestamps & muxer metadata (`creation_time`, Matroska `DateUTC`/`SegmentUID`, encoder tag, x264 SEI) | C | avformat muxer defaults; nothing in the tree sets them | Compare decoded frames, never file hash; fixed `creation_time` if bytes must match |
| D7 | Locale & timezone (`LC_NUMERIC`, `QLocale`, strftime keywords) | P, X | `main.cpp`, `localeHandling.cpp`, project `LC_NUMERIC` attr, `#localfiledate#` | `LC_ALL=C.UTF-8`, `TZ=UTC`, project authored with `LC_NUMERIC="C"` |
| D8 | Absolute paths (`root`, `target`, `passlogfile`, temp files, lumas, proxies) | X, and P via `#filename#` | `kdenlivedoc.cpp`, `renderrequest.cpp`, `projectitemmodel.cpp` | Relative resources, fixed checkout/output paths, XML lint, ban path keywords |
| D9 | User config & data leakage (interp, deinterlacer, presets, custom effects/lumas, `MLT_*` env) | P | `KdenliveSettings`, `RenderPresetRepository`, inherited `systemEnvironment()` | Fresh `HOME`/XDG, pinned config, scrubbed env |
| D10 | Library versions (MLT, FFmpeg, x264, frei0r, Movit, Qt, FreeType) | P, C | Whatever the runner image ships | Pinned container image by digest; version fingerprint in the report |
| D11 | Random / wall-clock effects (noise seed `-1`, grain, timer, `#createdate#`, tracker, stabilization) | P | Effect params in the test project itself | Fixed seeds, ban list, project lint |
| D12 | Source media (long-GOP decode/seek, VFR, edit lists, resampling) | P | Assets of the reference project | Lossless/intra sources, hash-pinned, native sample rate |
| D13 | Colour negotiation (`pix_fmt`, range, colorspace, rescale) | P | Consumer params + profile + FFmpeg defaults | Pin `pix_fmt`, profile colorspace; extract frames with pinned conversion |
| D14 | Snapshot XML churn (UUIDs, `sessionid`, attribute order, temp names, probe metadata) | X | `QUuid::createUuid()`, `QHashSeed` set in app but not renderer | Normalize before diffing; add `QHashSeed` to `kdenlive_render` |
| D15 | Display stack (QPA platform, HiDPI scale, font DPI) | P (titles) | `kdenlive_title` needs a `QApplication` | `QT_QPA_PLATFORM=offscreen`, scale 1, font DPI 96 |
| D16 | Audio specifics (channels, AAC priming, dither/resample) | P (audio) | GUI-only `channels`; codec defaults | PCM audio in golden profile; compare samples with stated tolerance |
| D17 | Two-pass & subtitle-embed second passes | C, P if stale stats | `setDocTwoPassParams()`, `RenderJob` subtitle mux | Not in golden profile |
| D18 | CPU architecture / SIMD / FMA | P (small) | x264/swscale/frei0r/Movit float paths | One arch per reference set; record CPU; tolerance policy |
| D19 | Shared state between parallel CI renders (caches, `.ass`, passlog) | P (flaky) | Temp dir, cache dirs keyed by session/path | Isolated workdir/`TMPDIR`/`HOME` per render |
| D20 | Asset mtimes (`#filedate#`) & checkout variance | P | Git checkout sets mtimes to checkout time | Ban date keywords or `touch` assets to a fixed time |

## 3. Findings in detail

### 3.1 Threading: MLT (`real_time`) and FFmpeg (`threads`) — D1, D2

The MCP render path sets neither. MLT's avformat consumer defaults
`real_time` to parallel processing with a thread count derived from
the machine, and FFmpeg defaults `threads=0` (auto) for encoders
that support it. Both change results, not just speed:

- **x264** with sliced threading (`threads>1` enables
  `--sliced-threads` behaviour through libavcodec) partitions the
  frame differently per thread count and produces a different
  bitstream; after lossy decode the pixels differ. x265's WPP/pool
  layout and VP9 tile/row-mt behave similarly. The GUI caps x265 at
  16 threads (`renderwidget.cpp`), which is itself a
  machine-dependent value once `encodethreads` is 0.
- **MLT parallel frame processing** (`real_time=-N`, N>1) renders
  frames concurrently. Filters with temporal state or history
  (denoisers, deinterlacers, trackers, anything reading
  neighbouring frames), frei0r plugins that keep static state, and
  avfilter graphs with frame threading can observe frames out of
  order or race. Even when each frame is pure, which worker computes
  it can matter for GPU/float paths (D3/D18).

Mitigation: the golden profile pins `threads=1` and `real_time=-1`
(single processing thread — the same value the GUI emits when
parallel processing is unchecked). Both keys are already on the MCP
params whitelist (`paramKeyAllowed()` in `render_tools.cpp`), so CI
can pass them today via `params` overrides with no code change.
Cost: a 5 s project renders slowly but deterministically; that is
the right trade for a reference. The benchmark profile (§6) is where
thread scaling gets measured, with the thread count recorded as part
of the result.

Also pin the decoder side: source decoding thread count follows the
same `threads` consumer property in MLT's avformat producer; with
lossless intra sources (D12) this is belt and braces.

### 3.2 GPU: Movit, hardware decode/encode — D3, D4

- **Movit/GLSL.** If `KdenliveSettings::gpu_accel()` is on, the GUI
  adds `glsl.=1` to the consumer and GPU effects become available in
  the project; the MCP path never adds it, so an MCP render of a
  project containing Movit effects silently falls back (or fails)
  differently from the GUI. Where Movit does run, results depend on
  the GPU vendor, driver GLSL compiler, and float precision —
  llvmpipe in CI vs. a discrete GPU on a dev machine will not match
  bit-for-bit, and may not match within a tight tolerance on
  gradients.
- **Hardware decode.** Both paths export
  `MLT_AVFORMAT_HWACCEL=<hwDecoding setting>` into the renderer
  environment (`render_tools.cpp`, `renderwidget.cpp`,
  `mltconnection.cpp`, `core.cpp`). VAAPI/NVDEC decode can differ
  from software decode in scaling, range conversion and error
  concealment.
- **Hardware encode.** Presets using `h264_vaapi`/`h264_nvenc`/AMF
  (gated by the `vaapiEnabled`/`amfEnabled`/`nvScalingEnabled`
  settings) are vendor- and driver-version-specific by design.
  `RenderJob` already sets `MLT_NO_VDPAU=1`; nothing else is forced
  off.

Mitigation: golden profile is software-only end to end —
`gpu_accel=false` in the pinned config, no `glsl.` param, empty
`hwDecoding`, `MLT_AVFORMAT_HWACCEL` unset in the environment (not
just empty in settings, since the env is inherited — D9), and a
software encoder (`libx264`). If Phase 16 wants GPU coverage, that
is a second reference set rendered on a named GPU/driver, compared
with a perceptual tolerance, never mixed with the software set.

### 3.3 Fonts — D5

No font files are bundled in this tree (no `.ttf`/`.otf` under
`data/`), and projects store font **family names**, not files:
`TitleDocument` writes `font.family()` into the title XML
(`src/titler/titledocument.cpp`), dynamic text defaults to family
"DejaVu Sans" (`data/effects/dynamictext.xml`), and subtitles go
through MLT `avfilter.subtitles` → libass with an
`av.force_style` string (`src/bin/model/subtitlemodel.cpp`). At
render time three different stacks resolve those names:

- titles: Qt (`QFont`/`QGraphicsView` in the `kdenlive_title`
  producer — the reason `kdenlive_render` is a full `QApplication`),
- dynamic text: Pango/fontconfig inside MLT,
- subtitles: libass/fontconfig.

If the named family is absent, each stack substitutes something
else, silently in headless mode (the missing-font resolution dialog
in `documentchecker.cpp`/`dcresolvedialog.cpp` is GUI-only). Even
with the same family present, hinting and antialiasing follow the
machine's fontconfig configuration (`~/.config/fontconfig`, distro
defaults), FreeType version, and the display DPI/scale (D15).
Generic families ("Sans", "Sans Serif") are an alias for "whatever
this machine prefers" and must never appear in the reference
project.

Mitigation, concretely:

1. Vendor the exact font files used by the reference project in the
   repo next to it (with their licences), e.g.
   `tests/render-golden/fonts/`.
2. Point fontconfig at only those files:
   `FONTCONFIG_FILE=tests/render-golden/fonts/fonts.conf` with a
   `<dir>` for the vendored fonts and a private cache dir; set
   `FONTCONFIG_PATH` accordingly. This covers Pango and libass.
3. Qt honours fontconfig on Linux, so the same config covers
   titles; additionally pin `QT_FONT_DPI=96` and
   `QT_SCALE_FACTOR=1` (D15).
4. Preflight in CI: `fc-match "<family>"` for every family named in
   the project must resolve to a vendored file, and the job fails
   (not warns) otherwise. A substitution that "looks close" is
   exactly the failure golden frames exist to catch — it must not
   be able to sneak into the reference set itself.
5. Reference-update PRs that change fonts are reviewed like code:
   the diff report will show every text frame changing, which is
   the point.

### 3.4 Locale and timezone — D7

The tree already fights this battle and mostly wins for numbers:
`ProjectItemModel::sceneList()` calls
`LocaleHandling::resetLocale()` before serializing (so keyframe
values use `.` as decimal point), `kdenlive_render` delivery mode
calls `resetAllLocale()` (`LC_ALL=C.UTF-8`, or `en_US.UTF-8` on
Windows/macOS) before spawning `melt`, and the project root records
`LC_NUMERIC` (the test dataset project carries `LC_NUMERIC="C"`) so
MLT parses numbers the way they were written. Remaining holes:

- The **main application** does not reset `LC_ALL`; `QLocale`
  defaults follow the system, so anything formatted through Qt
  (title text with numbers/dates, dynamic-text keywords evaluated
  in-process for preview) can differ between a pt-BR dev machine
  (decimal comma, `dd/MM/yyyy`) and a C-locale runner. On macOS,
  `main.cpp` even exports the system locale into `MLT_LC_NAME`.
- **Timezone**: dynamic-text keywords `#localfiledate#`,
  `#createdate %H:%M %D#` (strftime) and the timer/date effects
  render wall-clock or file times in local time. `#filedate#` is
  GMT; `#localfiledate#` is not. Container `creation_time` is UTC
  but derived from the wall clock (D6).
- **Collation** affects ordering anywhere names are sorted
  (preset lists, bin order) — cosmetic for pixels, relevant if CI
  diffs listings.

Mitigation: CI environment sets `LC_ALL=C.UTF-8`, `LANG=C.UTF-8`,
`TZ=UTC` for every process in the chain (app, `kdenlive_render`,
`melt`, frame extractor), the reference project is authored/saved
with `LC_NUMERIC="C"` (lint: assert the attribute), and
date/time keywords are on the ban list (D11) unless a frame is
specifically testing them — in which case `TZ=UTC` plus a fixed
asset mtime (D20) makes them deterministic.

### 3.5 Absolute paths in the project and snapshot — D8

Paths leak into the XML at several points:

- Project root: `KdenliveDoc` sets the document `root` attribute to
  the project's absolute directory (`src/doc/kdenlivedoc.cpp`).
  Clip `resource` properties are relative when the asset lives under
  the root (the dataset project uses bare `blue.mpg`), absolute
  otherwise.
- Render snapshot: `RenderRequest` passes the **temp directory**
  as the scene-list root (`projectSceneList(dir.absolutePath(), …)`
  where `dir` is the snapshot's folder), writes the consumer
  `target` as an absolute output path, and for two-pass an absolute
  `passlogfile` (`<output>_2pass.log`); x265 stats likewise.
- Subtitles: the `.ass` working file lives in temp with the
  session id in its name (`kdenlivedoc.cpp`,
  `"%1-%2.ass"` + `sessionId`).
- Luma wipes resolve against user data first
  (`AppLocalDataLocation/lumas`), then `$MLT_DATA/lumas`
  (`mltconnection.cpp`) — a custom luma in a dev's home directory
  shadows the stock one.
- Proxies: `RenderRequest` swaps proxies back to originals
  (`KdenliveDoc::useOriginals()`) unless proxy rendering was
  requested, so the golden render uses originals — good — but only
  if the proxy mapping in the project is intact; a project whose
  "original" is missing renders the proxy or black depending on
  what exists on that machine.

Pixel impact is normally zero, with one sharp exception: dynamic
text `#filename#` burns the clip's path into the frame, and
`#basename#` burns its file name. A reference project using
`#filename#` can never match across checkout paths.

Mitigation: assets committed in-repo next to the project, referenced
relatively; CI checks out to a fixed path and renders to a fixed
relative output name inside an isolated workdir with fixed `TMPDIR`
(D19); a lint over the snapshot XML fails on absolute `resource`/
`root` values outside an allowlist (the temp snapshot root and the
output target) and on `#filename#` anywhere in the project. This
lint doubles as a privacy check: golden artifacts uploaded from CI
should not contain a developer's home path.

### 3.6 Timestamps and container metadata — D6, D17

Nothing in the tree sets `creation_time`, `SOURCE_DATE_EPOCH` is not
read anywhere, and the MCP params whitelist does not allow
`meta.attr.*` keys — so the avformat muxer stamps what it wants:

- MP4/MOV: `creation_time`/`modification_time` from the wall clock,
  `encoder` tag with the FFmpeg version, and for x264 an SEI
  message containing the full encoder options string (which includes
  the thread count — D1 leaking into bytes).
- Matroska: `DateUTC` and a **random `SegmentUID`**; two renders of
  identical frames never produce identical `.mkv` bytes.
- `movflags=+faststart` (in the MCP mp4 format table and
  `data/profiles.xml`) rewrites the moov atom after encoding —
  deterministic given the same input, but one more reason bytes are
  the wrong comparison target.
- The subtitle-embed path re-muxes through a second FFmpeg
  `-c copy` into Matroska (`renderer/renderjob.cpp`), rewriting
  timestamps/UIDs again; two-pass encoding leaves a stats file
  whose stale reuse changes the second pass.

Mitigation: **compare decoded frames and decoded audio, never the
file.** Extract every frame (decode in order, select by frame
index, not by seeking to timestamps — start-time/edit-list handling
differs across FFmpeg versions) to a lossless form (PNG or raw
`rgb24`/`yuv420p`) with a pinned extractor command, hash or
perceptually diff those, and do the same for audio as PCM. If a
byte-identical artifact is ever required (e.g. for caching), that
needs code: allowlist `meta.attr.creation_time.markup` (and
friends) in `paramKeyAllowed()`, or add a deterministic flag to the
render tool (§7) that sets a fixed creation time and
`fflags=+bitexact`-equivalent consumer options. Until then, do not
hash the container and call it a regression.

### 3.7 User config, user data, inherited environment — D9

The render inherits the operator's machine through at least four
channels:

1. **`KdenliveSettings`** (the user's `kdenliverc`): `renderInterp`
   (default `bilinear`) and `renderDeinterlacer` (default `yadif`)
   are baked into every consumer element by
   `RenderRequest::setDocGeneralParams()`; `processingthreads`,
   `encodethreads`, `gpu_accel`, `hwDecoding`, `vaapiEnabled` etc.
   drive the GUI path and the env. A dev who set interpolation to
   `hyper` renders different scaled frames from CI.
2. **User presets/effects/transitions/lumas**: 
   `RenderPresetRepository` merges user presets (including
   KNewStuff-downloaded ones) with stock; custom effects and lumas
   in app-data shadow stock ones (D8). A preset name is not a
   stable identifier across machines.
3. **Inherited environment**: both `render_tools.cpp` and
   `renderjob.cpp` start from `QProcessEnvironment::systemEnvironment()`
   and add at most `MLT_AVFORMAT_HWACCEL`. `MLT_REPOSITORY`,
   `MLT_DATA`, `MLT_PROFILES_PATH`, `MLT_PROFILE`, `FREI0R_PATH`,
   `LADSPA_PATH`, `QT_*`, `FONTCONFIG_*`, `TZ`, `LANG` all flow
   through to `melt` if set in the CI job or a dev shell.
4. **Caches**: thumbnails, waveforms, proxy and analysis caches
   keyed by path/hash; a warm cache can mask a missing-asset or
   changed-asset problem that a cold CI run would expose (and vice
   versa, D19).

Mitigation: CI runs with a fresh `HOME` and XDG dirs inside the
workdir, installs a pinned `kdenliverc` from the repo (explicit
values for every setting named above, not reliance on defaults —
defaults change), invokes the render with a scrubbed environment
(allowlist: `PATH`, `HOME`, `TMPDIR`, `LC_ALL`, `LANG`, `TZ`,
`QT_QPA_PLATFORM`, `QT_FONT_DPI`, `QT_SCALE_FACTOR`,
`FONTCONFIG_FILE`, plus pinned `MLT_REPOSITORY`/`MLT_DATA` if the
image needs them), and uses explicit consumer `params` instead of a
named preset for the golden render, so preset-repository contents
cannot drift the result. The preflight fingerprint (§5) records
the config file hash and the effective params so a drift is visible
in the report, not just in the pixels.

### 3.8 Versions and architecture — D10, D18

MLT filters, FFmpeg encoders/scalers/resamplers, x264, frei0r,
Movit, Qt text layout and FreeType all change behaviour between
versions — usually as bug fixes, which is precisely what golden
frames will flag. That is desirable (a dependency bump that changes
pixels should be a reviewed reference update, not a surprise), but
only if the bump is visible. A floating runner image turns it into
random red CI.

Mitigation: run golden CI in a container image pinned by digest,
built from the repo; the job prints a fingerprint (kdenlive/melt/
ffmpeg/x264/Qt/FreeType/fontconfig versions, `fc-list` of vendored
fonts, CPU model, arch) into the report artifact. Reference frames
are per-architecture: x86_64 and arm64 float paths (swscale,
frei0r, FFT-based denoise, anything FMA) are not guaranteed
bit-identical, so either keep one arch as the golden arch or keep
two reference sets. x264's SIMD paths are designed to be
bit-identical across x86 feature levels, but "designed" is not a
contract CI should silently rely on across CPU generations —
record the CPU and treat a runner-pool change like an image bump.

### 3.9 The reference project itself — D11, D12, D20

Determinism is also a property of the test asset:

- **Random effects**: `avfilter.noise` seeds default to `-1`
  (random) for every component (`data/effects/avfilter/avfilter_noise.xml`);
  frei0r grain/noise and glitch-style effects have similar seeds or
  none. Every seed parameter in the project must be set explicitly
  to a fixed value; effects with no seed control go on a ban list
  for the reference project (or their frames get a documented
  tolerance region).
- **Wall-clock effects**: timer, dynamic-text date keywords
  (§3.4), GPS text. Banned unless specifically under test with
  `TZ=UTC` and fixed asset mtimes (`touch -d @0` after checkout;
  git does not preserve mtimes, so `#filedate#` otherwise renders
  the checkout time — D20).
- **Stateful analysis**: stabilization, tracking, loudness
  normalization and scene detection depend on analysis passes/files
  and on frame order (D2). If included for coverage, their analysis
  data must be committed with the project, not recomputed in CI.
- **Source media**: use lossless or intra-only sources (PNG
  sequence, FFV1, raw) generated by a committed script or committed
  directly, hash-pinned in a manifest the job verifies. Long-GOP
  H.264 sources make decode depend on seek accuracy, B-frame
  handling and hw/sw decoder differences; VFR sources and edit
  lists make frame-to-timestamp mapping version-dependent. Audio
  sources at the profile sample rate, so no resampling (and no
  resampler dither question) is involved.
- **Coverage vs. stability**: the 5 s project should concentrate
  effects/transitions/titles/keyframes/compositions (per PLAN), but
  every element added is a new non-determinism surface. The lint in
  §5 is what keeps that trade honest as the project grows.

### 3.10 Colour, scaling, audio negotiation — D13, D16

If `pix_fmt` is not pinned, the encoder negotiates it; range
(limited/full) defaults have changed across FFmpeg versions, and
the GUI's `color_range=pc` injection has no MCP equivalent (the key
is not even on the MCP whitelist). The profile's `colorspace`
(e.g. 709 in the dataset project) plus `rescale` interpolation from
settings (D9) decide conversion and scaling. Audio: the GUI injects
`channels` from the project, MCP does not, so channel layout falls
back to profile/consumer defaults; AAC adds encoder delay/priming
that shifts sample alignment by version, which will show up as a
duration/frame-count wobble in validation.

Mitigation: golden profile pins `pix_fmt=yuv420p`, the project
profile pins width/height/fps/colorspace, no rescale (render at
profile size), and audio is `pcm_s16le` so sample comparison is
exact and alignment is trivial. Frame extraction for comparison
uses one pinned command (explicit `format=` conversion and scale
flags) recorded in the fingerprint; comparing in the encoded
`yuv420p` domain avoids a second colour conversion entirely and is
preferred, with RGB PNGs generated only for the human-readable diff
report.

### 3.11 Snapshot XML churn — D14

Even with pixels stable, the intermediate `.mlt` snapshot is not:
clip/sequence UUIDs are `QUuid::createUuid()` at import, the
document carries a `sessionid` property, temp file names are
random, probe metadata (`meta.media.*`, `file_hash`) depends on the
FFmpeg build that probed the assets, and XML attribute order
follows `QHash` iteration. The main app already forces
`QHashSeed::setDeterministicGlobalSeed()` (`src/main.cpp`, with a
comment about deterministic attribute order) — but
`renderer/kdenlive_render.cpp` does not, and in delivery mode with
`-o` it rewrites the playlist through `QDomDocument`, so attribute
order there is per-process random.

Mitigation: never diff raw snapshot XML; normalize first (strip
`root`/`target`/`passlogfile`, UUIDs, `sessionid`, probe metadata;
sort attributes) if CI wants a snapshot-diff diagnostic. Code
follow-up (§7): set the deterministic hash seed in
`kdenlive_render` too — one line, removes a whole class of noise.

### 3.12 Display stack and parallel CI — D15, D19

`kdenlive_title` needs a `QApplication`; headless CI will use
`QT_QPA_PLATFORM=offscreen` (as the MCP harness already does) or
Xvfb. The choice, plus `QT_SCALE_FACTOR`/device-pixel-ratio and
font DPI, changes title rasterization. Pin offscreen, scale 1,
DPI 96, and `LIBGL_ALWAYS_SOFTWARE=1` if any GL path is exercised.
Parallel jobs must not share `HOME`, `TMPDIR`, cache dirs or output
paths: the subtitle `.ass`, two-pass stats and caches are keyed by
session/path and will cross-contaminate (flaky, not just
non-deterministic). One isolated workdir per render; CPU contention
then affects only wall time, which the benchmark — not the golden
job — is responsible for measuring on a quiet machine.

## 4. Tolerance policy

With the profile in §5, the expected result in the pinned image is
**bit-exact decoded frames**, and CI should assert exact hashes per
frame. Perceptual diff (the PLAN's "diff perceptual com tolerância")
is the fallback report, not the pass criterion: when hashes differ,
the job emits per-frame PSNR/SSIM (or a pixel-diff count with a
small per-channel epsilon), the divergent frame indices, and
side-by-side PNGs, so a reviewer can tell "one title moved 1px"
from "the encoder changed". A frame that differs only within the
epsilon still fails the exact check and requires either a fix or an
explicit reference update — tolerance decides how the failure is
*presented*, not whether it passes. Audio is exact PCM comparison
under the golden profile.

Updating references is an explicit, reviewed act (per PLAN): a PR
that regenerates goldens must include the diff report and the
fingerprint delta (what changed: code, image, fonts, project) that
justifies it. CI must never auto-update references on failure.

## 5. The golden profile (adoptable today)

Consumer params, passed as MCP `render` `params` overrides (all
keys already whitelisted; no named preset, so the preset repository
cannot drift):

```json
{
  "f": "matroska",
  "vcodec": "libx264",
  "crf": "0",
  "preset": "medium",
  "pix_fmt": "yuv420p",
  "g": "25",
  "threads": "1",
  "real_time": "-1",
  "acodec": "pcm_s16le"
}
```

Lossless video (`crf=0`) + PCM audio means the comparison measures
the timeline rendering, not encoder psychoacoustics; Matroska is
only a container here (its random `SegmentUID` is why we never hash
the file, §3.6). If lossless x264 at profile size is too slow in
CI, `crf=12` is an acceptable documented downgrade — still pinned,
still single-threaded — at the cost of encoder changes also moving
pixels.

Environment for every process in the chain:

```sh
LC_ALL=C.UTF-8 LANG=C.UTF-8 TZ=UTC
QT_QPA_PLATFORM=offscreen QT_SCALE_FACTOR=1 QT_FONT_DPI=96
LIBGL_ALWAYS_SOFTWARE=1
FONTCONFIG_FILE=$WORK/fonts/fonts.conf   # vendored fonts only
HOME=$WORK/home XDG_CONFIG_HOME=$WORK/home/.config \
XDG_DATA_HOME=$WORK/home/.local/share XDG_CACHE_HOME=$WORK/home/.cache
TMPDIR=$WORK/tmp
# explicitly unset: MLT_AVFORMAT_HWACCEL MLT_PROFILE FREI0R_PATH LADSPA_PATH
```

Plus: pinned `kdenliverc` installed into the fresh config home
(`gpu_accel=false`, `hwDecoding=` empty, `renderInterp=bilinear`,
`renderDeinterlacer=yadif`, `processingthreads=1`,
`encodethreads=1`, hw-encode toggles off), fixed checkout path,
assets `touch`ed to a fixed mtime, isolated workdir per render.

Preflight (fail the job, don't warn):

1. Asset manifest hashes match; project `LC_NUMERIC="C"`.
2. Project lint: no `#filename#`/date keywords (unless allowlisted
   with fixed mtime + `TZ=UTC`), no generic font families, every
   noise/grain seed explicitly fixed, no banned effects, resources
   relative.
3. `fc-match` for each project font family resolves inside the
   vendored fonts dir.
4. Snapshot lint: no absolute `resource` outside the allowlist.
5. Fingerprint written to the report: tool/library versions, image
   digest, config hash, effective consumer params, env allowlist,
   CPU/arch, font list.

Then: render via MCP `render` start/status, validate with
`render_validate`, extract all frames by index with the pinned
extractor, compare hashes exactly, and on mismatch produce the
perceptual report of §4.

## 6. Benchmark profile (separate on purpose)

The benchmark renders the same project the way a user would:
GUI-equivalent params (`real_time=-<processingthreads>`,
`threads=<encodethreads>`, a realistic lossy preset, GPU on if the
machine has it), on a quiet machine, reporting wall time, fps,
peak memory **and the full fingerprint** (threads, GPU, versions,
CPU) so numbers are comparable between versions and machines, as
PLAN requires. Benchmark output frames are never compared to
golden references; if a benchmark run wants a correctness sanity
check, it re-renders with the golden profile and compares that.

## 7. Code follow-ups (not in this document's patch)

Small changes that would move determinism from harness discipline
into the tool, in rough order of value:

1. `QHashSeed::setDeterministicGlobalSeed()` in
   `renderer/kdenlive_render.cpp`, matching `src/main.cpp` (D14).
2. A `deterministic: true` option on the MCP `render` start action
   that pins `threads=1`, `real_time=-1`, clears
   `MLT_AVFORMAT_HWACCEL` in the child env, and refuses hw codecs —
   so agents and CI get the golden profile without re-deriving it.
3. Whitelist additions for reproducibility keys: `color_range`,
   `meta.attr.creation_time.markup` (value-shape validated like the
   rest), so byte-stable containers become possible (D6, D13).
4. Job status reporting the **effective** consumer params and a
   small environment fingerprint (versions, hwaccel, threads), so
   "what actually rendered this" is answerable from the API.
5. Document (or close) the GUI/MCP param divergence of §1 —
   `channels`, metadata, timecode markup — so "render" means the
   same thing from both entry points.

Until those land, §5 is sufficient: every pin it needs is already
reachable through existing params, settings and environment.
