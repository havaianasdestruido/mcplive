<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# AI models catalog (Phase 15)

Documented catalog of every AI model/capability the editor has today or
plans to gain in Phase 15 (PLAN.md: "Mais modelos de IA, tudo no MCP").
For each model: approximate download size, license, minimum hardware,
local vs. cloud, backend/CLI, how to install, and the MCP tool that
exposes it.

Researched 2026-12-29. Sizes/licenses below come from the sources listed
at the end of each section; anything not confirmed against a source is
marked **⚠ unverified**. Licenses change and — the recurring trap in
this catalog — **the weights license often differs from the code
license**. Never bundle or redistribute a model on the strength of this
page alone; re-check the upstream license file for the exact artifact.

## Ground rules (from PLAN.md Phase 15)

- **Local first.** Every capability below has a local model that runs
  offline on the user's machine: no account, no per-use cost, media
  never leaves the disk. Cloud backends are **opt-in only**, enabled
  explicitly per provider, with the cost shown before the job starts
  and the exact data being uploaded stated in the confirmation.
- **Everything through MCP.** List installed/available models, download
  them (Phase 14 downloader), run as an async job with
  progress/cancel (`jobs` tool), and land the result on the timeline
  (clip, subtitle track, effect, mask) inside a transaction with undo.
- **No silent downloads.** Models are fetched on explicit request
  (user click or MCP `ai_models install`), with size and license shown
  first — several weights below are non-commercial and must be labeled
  as such in the UI/catalog before download.

## MCP surface: what exists vs. what is proposed

Existing today (see `tools-reference.md`): `transcribe`
(start/status/result/cancel/backends), `media_analyze`
(scenes/silence/beats via ffmpeg heuristics), `subtitles`
(incl. `from_transcription`), `audio_edit`, `effect_edit`, `jobs`.

Proposed for Phase 15 (names are proposals, not implemented — other
Phase 15 agents own the implementations):

| Proposed tool/action | Purpose |
|---|---|
| `ai_models` (`list`, `install`, `remove`, `info`) | Catalog: installed/available models with size, license, hardware fit; download via Phase 14 downloader with checksum + resume |
| `transcribe` (extend) | + `diarize`, word timestamps, language ID |
| `subtitles` (extend) | + `translate` action |
| `tts` (`voices`, `speak`, `dub`) | Text-to-speech and dubbing pipeline (transcribe → translate → speak → fit timing) |
| `media_analyze` (extend) | + `vad`, `objects`, `faces`, `scenes` (neural), `embed` (semantic search index) |
| `bin_search` (new) | Semantic search over the bin using CLIP embeddings |
| `ai_effect` (`matting`, `upscale`, `interpolate`, `colorize`, `stabilize`, `inpaint`, `denoise`, `separate`) | Generative/restoration jobs that bake to a new clip (or mask/effect) with undo |
| `ai_generate` (`image`, `video`) | Text/image-to-image and text/image-to-video generation into the bin |

All long-running actions follow the `transcribe` pattern: `start`
returns a `job_id`, poll via `jobs`, cancel via `jobs cancel`.

## 1. Speech-to-text (transcription) — EXISTS

### Whisper (OpenAI) — exists
- **Status:** in the editor (`src/pythoninterfaces/speechtotextwhisper.cpp`,
  `data/scripts/whisper/`, pinned `openai-whisper>=20240930,<=20250625`)
  and in MCP (`transcribe`, backends `kdenlive-whisper`,
  `whisper-cpp`, `openai-whisper`).
- **Sizes (ggml/whisper.cpp files):** tiny 75 MiB, base 142 MiB,
  small 466 MiB, medium 1.5 GiB, large-v3 2.9 GiB, large-v3-turbo
  1.5 GiB (547 MiB quantized q5_0). Runtime memory (whisper.cpp):
  ~273 MB (tiny) to ~3.9 GB (large). OpenAI's Python package wants
  ~1 GB VRAM (tiny/base) to ~10 GB (large), ~6 GB (turbo).
- **License:** MIT, code **and** weights. (One HF model card tags
  large-v3 Apache-2.0; the GitHub repo says MIT — either is permissive.)
- **Hardware:** CPU-only is fine up to `small`; `medium`+ wants a GPU
  or patience. whisper.cpp runs on CPU/Apple Silicon/Vulkan/CUDA with
  no Python.
- **Local/cloud:** local. (OpenAI's hosted Whisper API is a possible
  cloud opt-in; not wired, pricing ⚠ unverified.)
- **Backend/CLI:** `whisper` (Python), `whisper-cli` (whisper.cpp),
  `faster-whisper` (CTranslate2, MIT).
- **Install:** editor's model download dialog; or
  `pip install -U openai-whisper`; whisper.cpp models via its
  `download-ggml-model` script.
- **MCP:** `transcribe` ✅ implemented.

### Vosk (Alpha Cephei / Kaldi) — exists
- **Status:** in the editor (`speechtotextvosk.cpp`,
  `data/scripts/vosk/`) and MCP (`transcribe` backend `kdenlive-vosk`).
- **Sizes:** small models ~31–49 MB per language (pt small 31 MB,
  en-us small 40 MB); large models 1.3–2.3 GB. Small model runtime
  ~300 MB RAM; big models up to ~16 GB RAM.
- **License:** Apache-2.0 toolkit and most models — **per-model
  exceptions exist** (some AGPL/LGPL/CC-BY-NC-SA; the full-size
  Portuguese model is reported GPL-3.0). Check the model list entry
  before shipping a specific model.
- **Hardware:** CPU, streaming, Raspberry Pi class for small models.
  Worse accuracy than Whisper, especially pt-BR small (WER ~33–69%
  depending on test set) — keep as the lightweight/streaming option.
- **Local/cloud:** local only.
- **Backend/CLI:** `vosk` Python package / vosk-api.
- **Install:** editor download; models are zips from alphacephei.com.
- **MCP:** `transcribe` ✅ implemented.

### Diarization + word timestamps (pyannote / WhisperX) — new
- **What:** who spoke when; word-level alignment for karaoke subtitles
  and text-based editing.
- **Sizes:** pyannote pipelines are small (tens of MB ⚠ exact size
  unverified); WhisperX adds a wav2vec2 aligner per language.
- **License:** pyannote.audio code MIT; `segmentation-3.0` /
  `speaker-diarization-3.1` weights MIT but **gated** on Hugging Face
  (account + accept terms + token); newer `community-1` pipeline
  CC-BY-4.0 (attribution), also gated. WhisperX code BSD-2-Clause.
  Gating is a UX problem for a one-click install — Phase 14 downloader
  must surface the token step honestly or use the sherpa-onnx route
  (Apache-2.0 runtime; pyannote segmentation ONNX MIT + CAM++
  embeddings Apache-2.0, ~36 MB total, reported).
- **Hardware:** CPU workable, GPU faster; WhisperX full pipeline
  reported <8 GB VRAM.
- **Local/cloud:** local (HF token is only for the weight download).
- **Backend/CLI:** `pip install whisperx` / `pyannote.audio`;
  sherpa-onnx binaries.
- **MCP:** `transcribe` extension (proposed `diarize: true`).

Sources: whisper.cpp/OpenAI READMEs via
<https://huiahub.com/blog/transcribe-audio-locally-with-whisper>,
<https://alphacephei.com/vosk/models.html>,
<https://github.com/plnech/tuparles/blob/HEAD/docs/research/2026-06-23-diarization-sota.md>

## 2. Translation of subtitles — PARTIAL (SeamlessM4T exists)

### SeamlessM4T v2 large (Meta) — exists, non-commercial
- **Status:** already wired behind a setting
  (`data/scripts/whisper/seamlessquery.py`,
  `requirements-seamless.txt`, `enableSeamless`): Whisper transcribes,
  Seamless translates the text (~100 languages, also speech↔speech).
- **Size:** 2.31B params; safetensors ~9.2 GB fp32 (~4.6 GB fp16).
  The HF repo totals ~29.9 GB across duplicate formats — the
  downloader must fetch only the needed files.
- **License:** **CC-BY-NC-4.0 — non-commercial only.** This must be
  labeled in the UI; it cannot be the default translation path for
  monetized work.
- **Hardware:** GPU recommended (~6 GB VRAM fp16 class); CPU slow.
- **Backend/CLI:** `transformers` (`SeamlessM4Tv2Model`).
- **MCP:** not exposed yet → proposed `subtitles translate`
  with `backend: seamless` + license warning in the result.

### Argos Translate / OPUS-MT — new, recommended default
- **What:** offline per-language-pair translation (CTranslate2).
- **Sizes:** ~70–100 MB per language pair ⚠ (Argos packages; exact
  size varies by pair, unverified per pair).
- **License:** Argos code MIT, its model work stated MIT/CC0; OPUS-MT
  cards Apache-2.0 or CC-BY-4.0 depending on pair; individual package
  corpora may carry their own terms — verify per pair before bundling.
- **Hardware:** CPU, sub-second per sentence, ~1.2 GB RAM reported.
- **Backend/CLI:** `pip install argostranslate`; `argospm` packages.
- **MCP:** proposed `subtitles translate` default backend.

### NLLB-200 (Meta) — new, non-commercial
- **Sizes:** distilled-600M download ~2.5 GB fp32 (CT2 int8 conversion
  ~582 MB reported); distilled-1.3B ~5.5 GB; 3.3B larger. 200
  languages, best low-resource coverage.
- **License:** **CC-BY-NC-4.0 weights** (code MIT) — research model,
  non-commercial. Same labeling requirement as Seamless.
- **Hardware:** CPU workable (600M int8), GPU faster; ~3.1 GB RAM
  reported for 600M fp32 CPU sentence translation.
- **Backend/CLI:** `transformers` or CTranslate2 conversion.
- **MCP:** proposed `subtitles translate` opt-in backend.

Sources: <https://savrn.com/models/seamless-m4t-v2-large>,
<https://github.com/bevry-vibes/translation-comparison-en-id/blob/HEAD/docs/model-survey.md>,
<https://huggingface.co/OpenVoiceOS-Model-Exports/nllb-200-distilled-600M-onnx>

## 3. Text-to-speech and dubbing — new

### Piper — recommended default TTS
- **Sizes:** one ONNX file per voice, ~21–137 MB (medium voices
  typically 63–77 MB; pt-BR voices exist: cadu, edresson, faber, jeff
  in low/medium, medium ~60 MB).
- **License:** engine now GPL-3.0 (OHF-Voice/piper1-gpl; original
  rhasspy/piper was MIT and is archived). **Voices carry their own
  dataset licenses** — some are research-only (e.g. lessac). The
  catalog must show the per-voice `MODEL_CARD` license; do not treat
  the HF repo's MIT tag as proof for every voice. GPL-3.0 engine is
  compatible with this GPL fork.
- **Hardware:** CPU only, Raspberry Pi 4 class; faster than realtime.
- **Backend/CLI:** `piper` binary / `pip install piper-tts`
  (espeak-ng phonemizer + onnxruntime).
- **Install:** download `.onnx` + `.onnx.json` per voice from the
  piper-voices HF repo via `ai_models install`.
- **MCP:** proposed `tts speak` / `tts voices`.

### Kokoro-82M — higher quality TTS
- **Size:** 82M params, ~0.4 GB weights reported.
- **License:** Apache-2.0 code and weights. No cloning.
- **Hardware:** CPU or GPU.
- **Backend/CLI:** `pip install kokoro` (espeak-ng for some languages).
- **MCP:** proposed `tts speak` backend.

### Voice cloning / dubbing voices
- **OpenVoice V2 + MeloTTS:** MIT both, commercial OK; tone-color
  cloning from a short clip, 6 languages; converter ~0.13 GB plus a
  base TTS model; CPU-friendly. **Recommended cloning path.**
- **Chatterbox:** MIT, zero-shot cloning, 23+ languages, ~3.2 GB
  reported for the 0.5B model; outputs watermarked (reported).
- **XTTS-v2 (Coqui):** ~1.9–2.1 GB, 17 languages, 6 s reference —
  **CPML non-commercial, covering outputs too**, and Coqui shut down
  so no commercial license can be bought. Catalog: label and gate,
  never default.
- **F5-TTS:** code MIT, **weights CC-BY-NC** (Emilia data), 1.35 GB
  checkpoint, en/zh. Same gating as XTTS.
- **Dubbing pipeline** is composition, not a model: `transcribe` →
  `subtitles translate` → `tts speak` per cue with duration fitting
  (atempo within sane limits) → new audio track, all undoable.
  Lip-sync (e.g. Wav2Lip) is **not** in this catalog: license/quality
  ⚠ unverified, evaluate separately.
- **Ethics/consent:** cloning a real person's voice requires their
  consent; the MCP tool should require an explicit
  `voice_consent: true` acknowledgment for reference-audio cloning and
  keep generation local by default.
- **Cloud opt-in:** hosted TTS (e.g. ElevenLabs) only behind explicit
  provider enable + cost preview; pricing ⚠ unverified here.

Sources: <https://webdiga.com/local-text-to-speech-models/>,
<https://voicemodeler.com/guides/open-source-text-to-speech>,
<https://localaimaster.com/blog/elevenlabs-open-source-alternatives>

## 4. Matting / background removal — PARTIAL (SAM automask exists)

### SAM 2.1 (Meta) — exists as automask
- **Status:** in the editor (`src/pythoninterfaces/saminterface.cpp`,
  `data/scripts/automask/`, checkpoints listed in
  `sammodelsinfo.rc`): click an object, propagate the mask through
  the video. Not yet exposed over MCP.
- **Sizes:** tiny 156 MB, small 184 MB, base-plus 324 MB,
  large 898 MB (safetensors).
- **License:** Apache-2.0, code and checkpoints.
- **Hardware:** GPU recommended; reported peak ~0.4–0.9 GiB VRAM
  (fp16, 1080×1920) in one benchmark, ~6.5 GB peak for a 5 s video
  job in another — budget 4 GB+ VRAM for video propagation, CPU
  possible but slow ⚠.
- **Backend/CLI:** PyTorch (`sam2` package from GitHub archive, see
  `requirements-sam.txt`); ONNX exports exist.
- **MCP:** proposed `ai_effect matting` with `backend: sam2`
  (prompt point/box → mask clip / alpha), plus `media_analyze`
  object tracks.

### rembg models (u2net / isnet / birefnet) — new, stills + per-frame
- **Sizes:** u2net 176 MB, u2netp 4.7 MB, u2net_human_seg 176 MB,
  isnet-general-use ~179 MB, birefnet-general-lite 224 MB,
  birefnet-general ~973 MB.
- **License:** rembg code MIT; **weights differ per model**: u2net
  family Apache-2.0 (U-2-Net repo); isnet-general-use code Apache-2.0
  but weight provenance vs. the non-commercial DIS5K dataset is
  **unresolved ⚠**; BiRefNet MIT. **Warning:** current rembg defaults
  to `bria-rmbg` (RMBG-2.0, ~1 GB) whose license requires a paid
  agreement for commercial use — always pass `-m` explicitly and pin
  the version.
- **Hardware:** CPU fine for u2net/isnet (~1–2 GB RAM, sub-second to
  ~2 s per 1 MP image reported); BiRefNet wants a GPU.
- **Backend/CLI:** `pip install rembg[cpu]` (or `[gpu]`),
  `rembg i -m u2net in.png out.png`; per-frame for video (no temporal
  consistency — prefer SAM 2.1/RVM for video).
- **MCP:** proposed `ai_effect matting` backends `u2net`,
  `isnet-general-use` (with license caveat), `birefnet`.

### Robust Video Matting (RVM) + MediaPipe Selfie — new, person matting
- **RVM:** MobileNetV3 variant 15 MB ONNX, recurrent (temporally
  stable hair edges), **GPL-3.0** code and models (compatible with
  this fork); CPU realtime-ish at 720p reported, GPU faster.
- **MediaPipe Selfie Segmentation:** ~0.25 MB, Apache-2.0, people
  only, coarser edges; zero-download fallback candidate.
  MODNet (25.9 MB, Apache-2.0) is another permissive option.
- **MCP:** proposed `ai_effect matting` backends `rvm`, `mediapipe`.

Sources: <https://opensourcerobotics.dev/models/sam2/>,
<https://toolnest.ai/blog/free-background-remover-offline>,
<https://terryl.in/en/blog/concat-video-editor>

## 5. Upscale / restoration — new

### Real-ESRGAN — recommended
- **Sizes:** `realesr-general-x4v3` 4.6 MB (1.2M params, fast),
  `RealESRGAN_x4plus` ~64–67 MB (16.7M params, quality),
  `x4plus_anime_6B` ~18 MB, `x2plus` similar class.
- **License:** BSD-3-Clause, code and weights, commercial OK.
- **Hardware:** GPU strongly recommended for video (per-frame);
  reported ~3–4 GB VRAM at 512→2048, ~5.3 GB peak at 1024→4096
  (whole-GPU figures). Tile large frames. CPU possible, minutes per
  frame at photo sizes.
- **Backend/CLI:** PyTorch (`realesrgan` pip package), ONNX exports,
  or `realesrgan-ncnn-vulkan` binary (no Python/CUDA) ⚠ binary
  availability per platform unverified here.
- **Install:** weights from the Real-ESRGAN GitHub releases via
  `ai_models install`.
- **MCP:** proposed `ai_effect upscale` (scale 2x/4x, model choice),
  bakes a new clip; warn that 4x of 1080p is 8K-class render cost.

Video-native restoration (BasicVSR++/RealBasicVSR, GFPGAN face
restore) ⚠ not evaluated: licenses vary (some non-commercial);
evaluate before cataloging as installable.

Sources: <https://huggingface.co/qualcomm/Real-ESRGAN-x4plus/blob/main/README.md>,
<https://vram16.ullu-egg.com/en/models/real-esrgan/>

## 6. Stabilization — EXISTS (non-neural), Gyroflow candidate

- **vidstab (exists):** MLT/ffmpeg `vidstab` effect already ships
  (`data/effects/vidstab.xml`, "Stabilize"). Two-pass optical-flow
  stabilization, no model download, CPU. libvidstab is GPL-2.0
  (ffmpeg built with it becomes GPL — already true for this stack).
  Expose via existing `effect_edit`; a guided two-pass MCP workflow
  is proposed under `ai_effect stabilize` for convenience.
- **Gyroflow (new candidate):** gyroscope-telemetry stabilization for
  action cameras/phones, GPL-3.0 (with mdk-sdk linking exception in
  the official binary), Rust core + frei0r plugin that lists Kdenlive
  as a host. No neural model; needs gyro data in the file and a lens
  profile. Backend: Gyroflow CLI / frei0r plugin.
- Neural stabilization models ⚠ none cataloged: no permissively
  licensed, maintained option confirmed in this research.

Source: <https://github.com/gyroflow/gyroflow>

## 7. Detection: scenes, objects, faces — PARTIAL

### Scene cuts
- **ffmpeg scene score (exists):** `media_analyze scenes`, no model.
  Good at hard cuts, weak on dissolves.
- **TransNetV2 (new):** MIT code and weights, 7.62M params,
  ~29 MiB fp32 checkpoint (14.5 MiB fp16); CPU workable, GPU for
  feature-length. `pip install transnetv2-pytorch`.
- **PySceneDetect (new, non-neural):** BSD-3-Clause, no weights,
  `pip install scenedetect`; deterministic fallback.
- **MCP:** `media_analyze scenes` with `backend: ffmpeg|transnetv2|pyscenedetect` (proposed).

### Object detection / tracking
- **YOLO11 (Ultralytics):** weights 5.6 MB (n) / 19 MB (s) /
  41 MB (m) / 51 MB (l) / 115 MB (x), 80 COCO classes, CPU latency
  ~9–128 ms/frame by size (ONNX figures vary), GPU trivial.
  **License: AGPL-3.0 code and weights** (or paid Enterprise).
  AGPL in a GPL-3.0 fork: combinable, but the network clause travels
  with that component — legal review before bundling; safer as a
  user-installed optional backend, clearly labeled.
- **YOLOX:** Apache-2.0 alternative family (reported), sizes/quality
  ⚠ unverified in this pass — evaluate as the permissive default.
- **Grounding DINO + SAM 2.1:** open-vocabulary ("find the red car")
  prompting into masks; license/size ⚠ unverified here.
- **MCP:** proposed `media_analyze objects` returning tracks
  (frame ranges + boxes), feeding auto-reframe/masking.

### Face detection (for reframe/blur/tracking)
- **YuNet (OpenCV Zoo):** 233 KB ONNX, **MIT**, CPU realtime,
  boxes + 5 landmarks. Recommended default. (Training-set caveat
  noted by some packagers: WIDER FACE images are CC-BY-NC-ND while
  weights are released MIT ⚠ — same class of provenance question as
  isnet; flag, don't block.)
- **MediaPipe Face Mesh / BlazeFace:** Apache-2.0, 478 landmarks —
  for head-pose/mouth-open signals.
- **InsightFace:** code MIT but **pretrained models non-commercial
  research only** — do not catalog as installable default.
- **MCP:** proposed `media_analyze faces`; blur/anon workflow bakes
  via `ai_effect` or mask + mosaic effect.

Sources: <https://github.com/Breakthrough/PySceneDetect>,
<https://huggingface.co/shiwano/transnetv2-gguf>,
<https://docs.ultralytics.com/models/yolo11>,
<https://paulkinlan.github.io/web-ai-showcase/models/yunet-face-detection/>

## 8. VAD / silence removal — PARTIAL

- **ffmpeg silencedetect (exists):** `media_analyze silence` +
  `edit_workflow remove_silences`. Energy-based; cuts breaths and
  quiet speech.
- **Silero VAD (new, recommended):** ~2.3 MB ONNX, **MIT**, CPU
  (<1 ms per 32 ms window, 1 thread), 8/16 kHz, speech probability
  per 32 ms — much better silence cuts (keep breaths, drop noise).
  Backend: onnxruntime directly or `pip install silero-vad`
  (pulls torch — prefer raw ONNX). **MCP:** proposed
  `media_analyze vad` feeding `remove_silences` with padding params.

Source: <https://github.com/snakers4/silero-vad>

## 9. Audio separation / denoise — new

### Demucs (HTDemucs) — stem separation, license trap
- **Sizes:** `htdemucs` ~160 MB fp32 / 80 MB fp16 (42M params,
  4 stems: vocals/drums/bass/other); `htdemucs_6s` ~105/52 MB
  (adds guitar/piano); `htdemucs_ft` ~641/321 MB (4-model bag).
- **License:** code MIT, but **the author states the pretrained
  weights are not covered by MIT and are for scientific/research
  purposes** (upstream issues #327/#508, reported). HF re-hosts
  tagging `license:mit` do not override that. Catalog status:
  **opt-in with explicit non-commercial warning, never bundled**,
  pending legal review. (Stems of a song remain under the song's
  copyright regardless.)
- **Hardware:** CPU workable (15–30 s for a 2 min song reported),
  GPU ~2.6 GB VRAM peak reported.
- **Backend/CLI:** `pip install demucs`, `demucs -n htdemucs file.wav`.
- **MCP:** proposed `ai_effect separate` (stems as new bin clips /
  timeline tracks).

### DeepFilterNet3 — denoise, recommended
- **Size:** ~8.5 MB ONNX total (2.14M params), 48 kHz realtime.
- **License:** **MIT OR Apache-2.0, code and weights** — clean.
- **Hardware:** single CPU thread, dozens of times realtime.
- **Backend/CLI:** `pip install deepfilternet` (`deepFilter` CLI) or
  the official Rust `deep-filter` binary / LADSPA plugin.
- **MCP:** proposed `ai_effect denoise` (bake cleaned audio clip) or
  `audio_edit` extension. RNNoise (BSD-3-Clause, tiny) is the
  classic fallback ⚠ size unverified here.

Sources: <https://en.kou-works.jp/blog/separation-model-weights-research-only/>,
<https://vram16.ullu-egg.com/en/models/deepfilternet/>

## 10. Colorization — new

- **DDColor (recommended):** Apache-2.0 code and weights.
  `ddcolor_paper_tiny` 55M params (~111 MB fp16 ONNX),
  `ddcolor_modelscope`/`artistic`/`paper` 227.9M params
  (~457–470 MB fp16 ONNX; fp32 `.pth` ~912 MB). Predicts chroma
  only, keeps original luminance. CPU workable, CUDA faster;
  per-frame for video (flicker possible — no temporal model).
  Backend: PyTorch repo or ONNX export; weights on HF
  (`piddnad/DDColor-models`).
- **DeOldify:** MIT, artistic/stable/video models, ~4 GB+ VRAM
  reported for original code; upstream archived Oct 2024 — legacy
  option only.
- **MCP:** proposed `ai_effect colorize`.

Sources: <http://forgepc.co.uk/versus/ddcolor-vs-deoldify>,
<https://huggingface.co/Tbs4y/DDColor>

## 11. Frame interpolation — new

- **RIFE (recommended):** MIT code and weights (Practical-RIFE).
  Model files are small: ~12–24 MiB (fp16/fp32 GGUF conversions of
  4.26 reported; ncnn model dirs similar class ⚠ exact per-version
  size unverified). VRAM at 1080p reported ~2.4–2.8 GB for lite
  variants (VapourSynth ncnn-Vulkan measurements); a 4 GB GPU is a
  practical minimum for 1080p, CPU possible but slow.
- **Backend/CLI:** `rife-ncnn-vulkan` binary (MIT, portable,
  Win/Linux/macOS, no CUDA/PyTorch) — best fit for the Phase 14
  downloader; or PyTorch Practical-RIFE.
- **MCP:** proposed `ai_effect interpolate` (2x/4x fps or slow-mo
  retime), bakes a new clip.

Sources: <https://github.com/nihui/rife-ncnn-vulkan>,
<https://huggingface.co/shiwano/rife-gguf>

## 12. Generation (image / video) — new, heavy

### Image
- **SD 1.5:** ~2 GB fp16 checkpoint, 4–6 GB VRAM,
  CreativeML OpenRAIL-M (commercial allowed, use restrictions pass
  through on redistribution).
- **SDXL 1.0:** ~7 GB base checkpoint, 8 GB+ VRAM (fp8 on 8 GB,
  full precision ~12 GB), OpenRAIL++-M.
- **FLUX.1 [schnell]:** Apache-2.0, fp8 checkpoint ~17 GB,
  12 GB+ VRAM practical (quantized GGUF lower ⚠). FLUX.1 [dev] is
  **non-commercial** — gate/label like XTTS.
- **Backend/CLI:** diffusers (`pip install diffusers`) or a local
  ComfyUI instance driven over its API (user-installed, opt-in).
- **MCP:** proposed `ai_generate image` → bin clip; seed/params
  recorded in clip metadata for reproducibility.

### Video
- **Wan2.1:** Apache-2.0 code and weights. T2V-1.3B: ~8.19 GB VRAM
  official figure (480p, ~5 s clips); 14B: 24 GB+ class ⚠ (official
  README gives no 14B VRAM figure; third parties report 24–40 GB).
  Download size is much larger than the DiT alone (UMT5 text encoder
  ~4.7B params) ⚠ total unverified here.
- **LTX-Video:** code Apache-2.0 but weights under OpenRAIL/custom
  Lightricks terms by version — verify exact version before
  cataloging.
- **MCP:** proposed `ai_generate video` as a long job; cloud video
  generation only as explicit opt-in with cost preview (pricing
  ⚠ unverified, changes often).

Sources: <https://www.bestfreewebresources.com/how-to-run-stable-diffusion-locally-2026>,
<https://apidly.com/blog/batch-generate-images-with-the-comfyui-api-on-a-gpu-server>,
<https://nsfwaiplatforms.com/models/video-models/>

## 13. Semantic search in the bin — new

- **CLIP ViT-B/32 (OpenAI):** 605 MB fp32 (151M params, 512-d
  embeddings), **MIT** code and weights; CPU workable for indexing
  (batch thumbnails/keyframes), GPU faster. English-centric text
  encoder — pt-BR queries work worse; multilingual CLIP variants
  (e.g. SigLIP, OpenCLIP LAION) ⚠ license/size per variant to verify
  before choosing the default.
- **How:** index bin clips by sampled frames (1 fps or scene
  keyframes) into a local embedding store next to the project;
  query by text or by example frame; results as bin items + time
  ranges. Embeddings are derived data — keep them local, deletable,
  and out of the `.kdenlive` file (sidecar cache).
- **Backend/CLI:** `open_clip` / `transformers`, ONNX exports exist.
- **MCP:** proposed `media_analyze embed` (index job) +
  `bin_search` (query).

Source: <https://github.com/openai/CLIP>,
<https://mixpeek.com/models/clip-vit-base-patch32>

## 14. Also evaluated / not cataloged as defaults

- **Inpainting/object removal (LaMa etc.):** promising for
  `ai_effect inpaint` with SAM masks; license/size ⚠ unverified in
  this pass — research before adding.
- **Depth estimation, pose, OCR, audio tagging, beat tracking
  (neural):** plausible Phase 15+ additions; ffmpeg `beats` exists.
  Not researched here ⚠.
- **Cloud APIs** (hosted Whisper/TTS/translation/generation): allowed
  only as explicit opt-in per provider, key stored in the credential
  vault, cost + data-upload disclosure before each job, and never as
  a silent fallback when a local model is missing — the error must
  offer "install local model" first.

## License summary (the short version)

| Class | Models | Policy |
|---|---|---|
| Permissive (MIT/Apache/BSD) | Whisper, Vosk (most), SAM 2.1, u2net, BiRefNet, RVM is GPL (below), Real-ESRGAN, RIFE, DeepFilterNet, Silero VAD, YuNet, TransNetV2, PySceneDetect, DDColor, CLIP, Kokoro, OpenVoice, FLUX schnell, Wan2.1, Argos/OPUS-MT (per pair) | Default-eligible; still show license on install |
| Copyleft | Piper engine GPL-3.0, RVM GPL-3.0, Gyroflow GPL-3.0, YOLO11 AGPL-3.0 | Compatible with this GPL fork (AGPL needs legal review); label clearly |
| Non-commercial weights | SeamlessM4T, NLLB-200, XTTS-v2, F5-TTS, FLUX dev, Demucs weights (research-only per author), InsightFace models, rembg `bria-rmbg` default | Opt-in only, explicit warning, never bundled, never default |
| Unresolved provenance ⚠ | isnet-general-use weights, YuNet training set, per-voice Piper datasets, per-pair Argos corpora | Flag in catalog UI; verify before bundling/redistribution |

## Open questions for the integrator

1. Runtime strategy: one shared Python venv (today: separate whisper/
   vosk/sam venvs) vs. per-model venvs vs. native binaries
   (whisper.cpp, rife-ncnn-vulkan, deep-filter) — binaries avoid the
   Phase 14 Python-deps pain on Windows; ONNX Runtime as the common
   denominator covers Piper/Silero/YuNet/rembg/DDColor.
2. Where models live (per-user app data, shared across projects),
   checksum pinning, and disk-quota UX — the full catalog above is
   tens of GB if everything is installed.
3. Whether AGPL (YOLO11) and non-commercial weights are acceptable in
   the official catalog at all, or only as user-added custom entries.
4. GPU detection/queueing: several jobs at once will OOM consumer
   GPUs; the job system needs a per-device concurrency limit.
