/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "ai_models_tools.h"

#include "kdenlivesettings.h"
#include "mcp/jobs.h"
#include "mcp/permissions.h"
#include "mcp/tools/toolregistry.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QStandardPaths>
#include <QTimer>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <atomic>
#include <memory>
#include <utility>
#include <vector>

namespace Mcp {
namespace {

// ---------------------------------------------------------------- catalog
//
// Curated, local-first. Sizes are approximate download sizes
// (size_approx=true): upstream re-exports change them, so they are a
// planning hint, never a promise. download_url is only set where a
// stable direct file URL is known; empty means "no verified direct
// download yet" and the download action says so honestly instead of
// guessing a URL (Phase 14 owns the general downloader: resume,
// integrity, Python deps). Cloud entries are opt-in only: they need
// an explicit allow_cloud plus the named API-key env var, and their
// cost_note must be shown to the user before any use by ai_* tools.

struct ModelEntry {
    QString id;
    QString capability; // translate|voice|matting|upscale|stabilize|detect|silence|separate|denoise|colorize|interpolate|generate|semantic-search|transcribe
    QString name;
    QString backend; // runtime that executes it (python venv, ncnn, ffmpeg, cloud api, ...)
    QString license;
    qint64 sizeMb = 0; // approximate download size; 0 = nothing to download
    QString hardware; // minimum practical hardware
    bool cloud = false;
    QString downloadUrl; // empty = no verified direct download
    QString apiKeyEnv; // cloud only
    QString costNote; // cloud only
    QString notes;
};

ModelEntry local(QString id, QString capability, QString name, QString backend, QString license, qint64 sizeMb, QString hardware, QString downloadUrl,
                 QString notes)
{
    ModelEntry entry;
    entry.id = std::move(id);
    entry.capability = std::move(capability);
    entry.name = std::move(name);
    entry.backend = std::move(backend);
    entry.license = std::move(license);
    entry.sizeMb = sizeMb;
    entry.hardware = std::move(hardware);
    entry.cloud = false;
    entry.downloadUrl = std::move(downloadUrl);
    entry.notes = std::move(notes);
    return entry;
}

ModelEntry cloudEntry(QString id, QString capability, QString name, QString backend, QString license, QString apiKeyEnv, QString costNote, QString notes)
{
    ModelEntry entry;
    entry.id = std::move(id);
    entry.capability = std::move(capability);
    entry.name = std::move(name);
    entry.backend = std::move(backend);
    entry.license = std::move(license);
    entry.sizeMb = 0;
    entry.hardware = QStringLiteral("none locally; network + account required");
    entry.cloud = true;
    entry.apiKeyEnv = std::move(apiKeyEnv);
    entry.costNote = std::move(costNote);
    entry.notes = std::move(notes);
    return entry;
}

const std::vector<ModelEntry> &catalogEntries()
{
    static const std::vector<ModelEntry> entries = {
        // --- transcribe (Phase 6 tool executes these) ---
        local(QStringLiteral("whisper-cpp-tiny"), QStringLiteral("transcribe"), QStringLiteral("Whisper tiny (ggml)"), QStringLiteral("whisper.cpp CLI"),
              QStringLiteral("MIT"), 75, QStringLiteral("CPU, ~0.4 GB RAM; faster than realtime on most CPUs"),
              QStringLiteral("https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-tiny.bin"),
              QStringLiteral("Multilingual, lowest accuracy; good for drafts and language detection.")),
        local(QStringLiteral("whisper-cpp-base"), QStringLiteral("transcribe"), QStringLiteral("Whisper base (ggml)"), QStringLiteral("whisper.cpp CLI"),
              QStringLiteral("MIT"), 142, QStringLiteral("CPU, ~0.6 GB RAM"),
              QStringLiteral("https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.bin"),
              QStringLiteral("Balanced default for subtitles on CPU-only machines.")),
        local(QStringLiteral("whisper-cpp-small"), QStringLiteral("transcribe"), QStringLiteral("Whisper small (ggml)"), QStringLiteral("whisper.cpp CLI"),
              QStringLiteral("MIT"), 466, QStringLiteral("CPU, ~1.2 GB RAM; GPU recommended for long media"),
              QStringLiteral("https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-small.bin"),
              QStringLiteral("Noticeably better pt-BR accuracy than base; slower on CPU.")),
        local(QStringLiteral("vosk-small-en-us"), QStringLiteral("transcribe"), QStringLiteral("Vosk small English US"), QStringLiteral("vosk (python venv)"),
              QStringLiteral("Apache-2.0"), 40, QStringLiteral("CPU, ~0.3 GB RAM; realtime"),
              QStringLiteral("https://alphacephei.com/vosk/models/vosk-model-small-en-us-0.15.zip"),
              QStringLiteral("Zip archive: extract into the model folder after download. English only; other languages are separate Vosk models.")),
        cloudEntry(QStringLiteral("openai-whisper-api"), QStringLiteral("transcribe"), QStringLiteral("OpenAI Whisper API"), QStringLiteral("cloud API"),
                   QStringLiteral("proprietary service"), QStringLiteral("OPENAI_API_KEY"),
                   QStringLiteral("Paid per minute of audio; audio leaves the machine."),
                   QStringLiteral("Opt-in only. Local whisper.cpp is preferred (privacy/cost).")),

        // --- translate ---
        local(QStringLiteral("argos-translate"), QStringLiteral("translate"), QStringLiteral("Argos Translate (per-language packages)"),
              QStringLiteral("argos-translate (python venv)"), QStringLiteral("MIT engine; per-language package licenses vary"), 100,
              QStringLiteral("CPU, ~0.5 GB RAM"), QString(),
              QStringLiteral("Offline subtitle/text translation. Size is per language pair package (~100 MB each), installed via the Argos package index, not a single file.")),
        local(QStringLiteral("nllb-200-distilled-600m"), QStringLiteral("translate"), QStringLiteral("NLLB-200 distilled 600M"),
              QStringLiteral("transformers/CTranslate2 (python venv)"), QStringLiteral("CC-BY-NC-4.0 (non-commercial)"), 2400,
              QStringLiteral("CPU works slowly, ~2 GB RAM; GPU recommended"), QString(),
              QStringLiteral("200 languages, strong quality. NON-COMMERCIAL license: warn before using in monetized videos.")),
        cloudEntry(QStringLiteral("deepl-api"), QStringLiteral("translate"), QStringLiteral("DeepL API"), QStringLiteral("cloud API"),
                   QStringLiteral("proprietary service"), QStringLiteral("DEEPL_API_KEY"),
                   QStringLiteral("Paid per character beyond the free tier; text leaves the machine."),
                   QStringLiteral("Opt-in only.")),

        // --- voice (TTS / dubbing) ---
        local(QStringLiteral("piper-voices"), QStringLiteral("voice"), QStringLiteral("Piper TTS voices"), QStringLiteral("piper (onnxruntime)"),
              QStringLiteral("MIT engine; voice dataset licenses vary per voice"), 63, QStringLiteral("CPU, realtime, ~0.3 GB RAM"), QString(),
              QStringLiteral("Size per voice (.onnx + .onnx.json pair). Fast local narration; pt-BR voices exist in the piper-voices collection.")),
        local(QStringLiteral("coqui-xtts-v2"), QStringLiteral("voice"), QStringLiteral("Coqui XTTS v2 (voice cloning)"),
              QStringLiteral("coqui-tts (python venv)"), QStringLiteral("CPML (non-commercial)"), 1800,
              QStringLiteral("GPU strongly recommended, ~4 GB VRAM; CPU is very slow"), QString(),
              QStringLiteral("Multilingual TTS + voice cloning from a short sample. NON-COMMERCIAL license; cloning needs the speaker's consent.")),
        cloudEntry(QStringLiteral("elevenlabs-api"), QStringLiteral("voice"), QStringLiteral("ElevenLabs TTS API"), QStringLiteral("cloud API"),
                   QStringLiteral("proprietary service"), QStringLiteral("ELEVENLABS_API_KEY"),
                   QStringLiteral("Paid per character / credits; text and voice samples leave the machine."),
                   QStringLiteral("Opt-in only. Never generate extra takes silently: credits are finite.")),

        // --- matting (background removal / automask) ---
        local(QStringLiteral("sam2.1-hiera-tiny"), QStringLiteral("matting"), QStringLiteral("SAM 2.1 hiera tiny"),
              QStringLiteral("sam2 (python venv, Kdenlive automask)"), QStringLiteral("Apache-2.0"), 156,
              QStringLiteral("GPU recommended, ~2 GB VRAM; CPU usable for short clips"),
              QStringLiteral("https://dl.fbaipublicfiles.com/segment_anything_2/092824/sam2.1_hiera_tiny.pt"),
              QStringLiteral("Promptable video segmentation; same family as Kdenlive's built-in automask (legacy installs under AppData/sam2models).")),
        local(QStringLiteral("rvm-mobilenetv3"), QStringLiteral("matting"), QStringLiteral("Robust Video Matting (MobileNetV3)"),
              QStringLiteral("onnxruntime / torch (python venv)"), QStringLiteral("GPL-3.0"), 15,
              QStringLiteral("CPU realtime at 720p, ~0.5 GB RAM"), QString(),
              QStringLiteral("Automatic human matting without prompts; great for talking-head background removal.")),
        local(QStringLiteral("modnet"), QStringLiteral("matting"), QStringLiteral("MODNet"), QStringLiteral("onnxruntime"),
              QStringLiteral("Apache-2.0"), 25, QStringLiteral("CPU, ~0.5 GB RAM"), QString(),
              QStringLiteral("Portrait matting; fast, less temporally stable than RVM on video.")),

        // --- upscale / restore ---
        local(QStringLiteral("realesrgan-x4plus"), QStringLiteral("upscale"), QStringLiteral("Real-ESRGAN x4plus"),
              QStringLiteral("realesrgan-ncnn-vulkan or torch (python venv)"), QStringLiteral("BSD-3-Clause"), 64,
              QStringLiteral("GPU (Vulkan/CUDA) recommended; CPU very slow per frame"), QString(),
              QStringLiteral("General 4x upscale/restoration. Video use = frame sequence job; warn about render time.")),
        local(QStringLiteral("realesr-animevideov3"), QStringLiteral("upscale"), QStringLiteral("Real-ESRGAN anime video v3"),
              QStringLiteral("realesrgan-ncnn-vulkan"), QStringLiteral("BSD-3-Clause"), 3,
              QStringLiteral("GPU (Vulkan) recommended; much lighter than x4plus"), QString(),
              QStringLiteral("Anime/cartoon video upscale (2x/3x/4x variants); small and fast.")),

        // --- stabilize ---
        local(QStringLiteral("ffmpeg-vidstab"), QStringLiteral("stabilize"), QStringLiteral("ffmpeg vid.stab (classical, not neural)"),
              QStringLiteral("ffmpeg libvidstab"), QStringLiteral("GPL-2.0-or-later (ffmpeg build dependent)"), 0,
              QStringLiteral("CPU, ~0.5 GB RAM"), QString(),
              QStringLiteral("No model download: two-pass classical stabilization already in ffmpeg builds with libvidstab. Honest baseline until a neural stabilizer is vetted.")),
        local(QStringLiteral("gyroflow"), QStringLiteral("stabilize"), QStringLiteral("Gyroflow (gyro-metadata stabilization)"),
              QStringLiteral("external gyroflow CLI"), QStringLiteral("GPL-3.0"), 0, QStringLiteral("GPU recommended for preview; CPU export works"),
              QString(), QStringLiteral("Uses camera gyro metadata (GoPro/DJI/etc.) when present; not a learned model and not bundled.")),

        // --- detect (scene / objects / faces) ---
        local(QStringLiteral("yolov8n"), QStringLiteral("detect"), QStringLiteral("YOLOv8n object detection"),
              QStringLiteral("ultralytics (python venv) or onnxruntime"), QStringLiteral("AGPL-3.0"), 6,
              QStringLiteral("CPU realtime at 640px, ~0.5 GB RAM"),
              QStringLiteral("https://github.com/ultralytics/assets/releases/download/v8.3.0/yolov8n.pt"),
              QStringLiteral("80 COCO classes. AGPL license: fine for personal use, flag for commercial distribution.")),
        local(QStringLiteral("mediapipe-face"), QStringLiteral("detect"), QStringLiteral("MediaPipe face detection/landmarks"),
              QStringLiteral("mediapipe (python venv)"), QStringLiteral("Apache-2.0"), 5, QStringLiteral("CPU realtime, ~0.3 GB RAM"), QString(),
              QStringLiteral("Face boxes + landmarks for auto-reframe/follow-face scripts.")),
        local(QStringLiteral("pyscenedetect"), QStringLiteral("detect"), QStringLiteral("PySceneDetect (classical scene cuts)"),
              QStringLiteral("scenedetect (python venv)"), QStringLiteral("BSD-3-Clause"), 0, QStringLiteral("CPU, decode-bound"), QString(),
              QStringLiteral("No weights: content/adaptive scene-cut detection. Pairs with silence removal for rough cuts.")),

        // --- silence (VAD) ---
        local(QStringLiteral("silero-vad"), QStringLiteral("silence"), QStringLiteral("Silero VAD"), QStringLiteral("onnxruntime / torch"),
              QStringLiteral("MIT"), 2, QStringLiteral("CPU realtime, negligible RAM"), QString(),
              QStringLiteral("Voice-activity detection for silence cutting; far more robust than level thresholds on noisy audio.")),
        local(QStringLiteral("ffmpeg-silencedetect"), QStringLiteral("silence"), QStringLiteral("ffmpeg silencedetect (classical)"),
              QStringLiteral("ffmpeg"), QStringLiteral("LGPL/GPL (ffmpeg build dependent)"), 0, QStringLiteral("CPU, decode-bound"), QString(),
              QStringLiteral("No model: level-threshold silence ranges, already used by edit_workflow remove_silences.")),

        // --- separate (stems) ---
        local(QStringLiteral("demucs-htdemucs"), QStringLiteral("separate"), QStringLiteral("Demucs HTDemucs (4 stems)"),
              QStringLiteral("demucs (python venv)"), QStringLiteral("MIT"), 80,
              QStringLiteral("GPU recommended; CPU ~1x-3x realtime, ~2 GB RAM"), QString(),
              QStringLiteral("Vocals/drums/bass/other separation; weights fetched by demucs itself on first run.")),
        local(QStringLiteral("spleeter-2stems"), QStringLiteral("separate"), QStringLiteral("Spleeter 2 stems"),
              QStringLiteral("spleeter (python venv)"), QStringLiteral("Apache-2.0"), 75, QStringLiteral("CPU, ~1 GB RAM"), QString(),
              QStringLiteral("Vocals/accompaniment split; older and lighter than Demucs, lower quality.")),

        // --- denoise ---
        local(QStringLiteral("deepfilternet3"), QStringLiteral("denoise"), QStringLiteral("DeepFilterNet3"),
              QStringLiteral("deepfilternet (python venv) / ONNX"), QStringLiteral("MIT OR Apache-2.0"), 10,
              QStringLiteral("CPU realtime, ~0.5 GB RAM"), QString(),
              QStringLiteral("Speech enhancement/denoise; strong on room noise and fans.")),
        local(QStringLiteral("rnnoise"), QStringLiteral("denoise"), QStringLiteral("RNNoise"), QStringLiteral("librnnoise / ffmpeg arnndn"),
              QStringLiteral("BSD-3-Clause"), 1, QStringLiteral("CPU realtime, negligible RAM"), QString(),
              QStringLiteral("Tiny classical-neural denoiser; ffmpeg arnndn needs a .rnnn model file.")),

        // --- colorize ---
        local(QStringLiteral("ddcolor"), QStringLiteral("colorize"), QStringLiteral("DDColor"), QStringLiteral("torch (python venv)"),
              QStringLiteral("Apache-2.0"), 900, QStringLiteral("GPU recommended, ~4 GB VRAM; CPU slow per frame"), QString(),
              QStringLiteral("Photo/video colorization; per-frame job, temporal flicker possible.")),
        local(QStringLiteral("deoldify"), QStringLiteral("colorize"), QStringLiteral("DeOldify"), QStringLiteral("torch (python venv)"),
              QStringLiteral("MIT (code); weights license per release"), 250, QStringLiteral("GPU recommended, ~4 GB VRAM"), QString(),
              QStringLiteral("Older colorizer with video mode; check weight license before commercial use.")),

        // --- interpolate (frame interpolation / slow motion) ---
        local(QStringLiteral("rife-v4"), QStringLiteral("interpolate"), QStringLiteral("RIFE v4"), QStringLiteral("rife-ncnn-vulkan or torch"),
              QStringLiteral("MIT"), 50, QStringLiteral("GPU (Vulkan/CUDA) recommended; CPU very slow"), QString(),
              QStringLiteral("2x-8x frame interpolation for slow motion / fps conversion.")),
        local(QStringLiteral("film"), QStringLiteral("interpolate"), QStringLiteral("FILM (frame interpolation)"),
              QStringLiteral("tensorflow/torch (python venv)"), QStringLiteral("Apache-2.0"), 130,
              QStringLiteral("GPU recommended, ~4 GB VRAM"), QString(),
              QStringLiteral("Handles large motion well; heavier runtime than RIFE-ncnn.")),

        // --- generate (image/video) ---
        local(QStringLiteral("sdxl-turbo"), QStringLiteral("generate"), QStringLiteral("SDXL Turbo (image generation)"),
              QStringLiteral("diffusers (python venv)"), QStringLiteral("Stability AI Community License (check terms)"), 7000,
              QStringLiteral("GPU required in practice, >=8 GB VRAM"), QString(),
              QStringLiteral("Few-step text-to-image for thumbnails/backgrounds. Large download; license has revenue conditions.")),
        cloudEntry(QStringLiteral("replicate-api"), QStringLiteral("generate"), QStringLiteral("Replicate (hosted image/video models)"),
                   QStringLiteral("cloud API"), QStringLiteral("proprietary service; per-model licenses vary"), QStringLiteral("REPLICATE_API_TOKEN"),
                   QStringLiteral("Paid per run/second; prompts and inputs leave the machine."),
                   QStringLiteral("Opt-in only; quote the per-run cost before generating.")),
        cloudEntry(QStringLiteral("runway-api"), QStringLiteral("generate"), QStringLiteral("Runway (hosted video generation)"),
                   QStringLiteral("cloud API"), QStringLiteral("proprietary service"), QStringLiteral("RUNWAY_API_KEY"),
                   QStringLiteral("Paid credits per second of generated video; inputs leave the machine."),
                   QStringLiteral("Opt-in only.")),

        // --- semantic-search (bin search by meaning) ---
        local(QStringLiteral("clip-vit-b32"), QStringLiteral("semantic-search"), QStringLiteral("CLIP ViT-B/32 (image+text embeddings)"),
              QStringLiteral("onnxruntime / transformers (python venv)"), QStringLiteral("MIT"), 600,
              QStringLiteral("CPU usable for indexing, ~1.5 GB RAM; GPU speeds up large bins"), QString(),
              QStringLiteral("Embed bin thumbnails/frames once, then search the bin by text description. Quantized ONNX exports are ~150 MB.")),
        local(QStringLiteral("siglip-base"), QStringLiteral("semantic-search"), QStringLiteral("SigLIP base (image+text embeddings)"),
              QStringLiteral("transformers (python venv)"), QStringLiteral("Apache-2.0"), 800,
              QStringLiteral("CPU usable for indexing, ~2 GB RAM"), QString(),
              QStringLiteral("Stronger retrieval than CLIP-B/32 at similar size.")),
    };
    return entries;
}

const ModelEntry *findEntry(const QString &id)
{
    // Hash index built once: findEntry/capabilities used to linear-scan
    // (capabilities with an O(n^2) contains) on every action call.
    static const QHash<QString, const ModelEntry *> byId = [] {
        QHash<QString, const ModelEntry *> map;
        for (const ModelEntry &entry : catalogEntries()) {
            map.insert(entry.id, &entry);
        }
        return map;
    }();
    return byId.value(id, nullptr);
}

const QStringList &capabilities()
{
    static const QStringList caps = [] {
        QStringList out;
        for (const ModelEntry &entry : catalogEntries()) {
            if (!out.contains(entry.capability)) {
                out.append(entry.capability);
            }
        }
        return out;
    }();
    return caps;
}

// ------------------------------------------------------------- disk state

QString modelDir(const QString &id)
{
    return QDir(aiModelsRootDir()).absoluteFilePath(id);
}

// A model counts as installed when its directory holds at least one
// non-.part file. Archives (.zip) count as present but flagged: the
// capability tool still needs the extracted contents.
struct InstallState {
    bool installed = false;
    bool archiveOnly = false;
    qint64 bytes = 0;
    QString path;
};

InstallState installStateInDir(const QString &path)
{
    InstallState state;
    state.path = path;
    const QDir dir(state.path);
    if (!dir.exists()) {
        return state;
    }
    bool hasPayload = false;
    bool hasArchive = false;
    const QFileInfoList files = dir.entryInfoList(QDir::Files | QDir::NoDotAndDotDot);
    for (const QFileInfo &file : files) {
        if (file.fileName().endsWith(QLatin1String(".part"))) {
            continue;
        }
        state.bytes += file.size();
        if (file.suffix() == QLatin1String("zip") || file.suffix() == QLatin1String("tar") || file.suffix() == QLatin1String("gz")) {
            hasArchive = true;
        } else if (file.size() > 0) {
            hasPayload = true;
        }
    }
    // One level of extracted subdirectory (e.g. an unzipped Vosk model).
    if (!hasPayload) {
        const QFileInfoList subdirs = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QFileInfo &subdir : subdirs) {
            const QDir sub(subdir.absoluteFilePath());
            if (!sub.entryList(QDir::Files | QDir::NoDotAndDotDot).isEmpty()) {
                hasPayload = true;
                break;
            }
        }
    }
    state.installed = hasPayload || hasArchive;
    state.archiveOnly = hasArchive && !hasPayload;
    return state;
}

InstallState installState(const ModelEntry &entry)
{
    return installStateInDir(modelDir(entry.id));
}

// One root listing per catalog/list/status action instead of probing
// all 36 model dirs (each probe recomputed the models root and hit
// the filesystem): only directories that actually exist are scanned,
// and callers reuse the result instead of re-scanning per entry
// (list/download used to scan twice: once to filter, once in
// entryJson). Absent id = not installed.
QHash<QString, InstallState> scanInstalled()
{
    QHash<QString, InstallState> out;
    const QDir root(aiModelsRootDir());
    const QStringList present = root.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : present) {
        const ModelEntry *entry = findEntry(name);
        if (!entry || entry->cloud) {
            continue;
        }
        out.insert(name, installStateInDir(root.absoluteFilePath(name)));
    }
    return out;
}

// Legacy Kdenlive-managed installs (pre-Phase-15): reported, never
// removed or overwritten by this tool.
QJsonArray legacyInstalls()
{
    QJsonArray out;
    const auto addDir = [&out](const QString &kind, const QString &path, const QStringList &nameFilters) {
        if (path.isEmpty()) {
            return;
        }
        const QDir dir(path);
        if (!dir.exists()) {
            return;
        }
        const QStringList names = dir.entryList(nameFilters, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
        if (names.isEmpty()) {
            return;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("kind"), kind);
        entry.insert(QStringLiteral("path"), dir.absolutePath());
        QJsonArray models;
        for (const QString &name : names) {
            models.append(name);
        }
        entry.insert(QStringLiteral("models"), models);
        entry.insert(QStringLiteral("managed_by"), QStringLiteral("kdenlive-settings"));
        out.append(entry);
    };
    addDir(QStringLiteral("whisper"), KdenliveSettings::whisperModelFolder(), {QStringLiteral("*.pt"), QStringLiteral("*.bin")});
    addDir(QStringLiteral("vosk"), KdenliveSettings::vosk_folder_path(), {QStringLiteral("*")});
    const QString samDir = QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).absoluteFilePath(QStringLiteral("sam2models"));
    addDir(QStringLiteral("sam2"), samDir, {QStringLiteral("*.pt")});
    return out;
}

// Static part of an entry (everything except api_key_present and the
// install state) is identical for the process lifetime: build the 36
// base objects once and copy-on-write them per call instead of ~15
// inserts with fresh QString keys per entry per action.
QJsonObject entryBaseJson(const ModelEntry &entry)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("id"), entry.id);
    obj.insert(QStringLiteral("capability"), entry.capability);
    obj.insert(QStringLiteral("name"), entry.name);
    obj.insert(QStringLiteral("backend"), entry.backend);
    obj.insert(QStringLiteral("license"), entry.license);
    obj.insert(QStringLiteral("size_mb_approx"), static_cast<qint64>(entry.sizeMb));
    obj.insert(QStringLiteral("size_approx"), true);
    obj.insert(QStringLiteral("hardware_min"), entry.hardware);
    obj.insert(QStringLiteral("location"), entry.cloud ? QStringLiteral("cloud") : QStringLiteral("local"));
    obj.insert(QStringLiteral("downloadable"), !entry.cloud && !entry.downloadUrl.isEmpty());
    if (!entry.downloadUrl.isEmpty()) {
        obj.insert(QStringLiteral("download_url"), entry.downloadUrl);
    }
    if (entry.cloud) {
        obj.insert(QStringLiteral("opt_in_required"), true);
        obj.insert(QStringLiteral("api_key_env"), entry.apiKeyEnv);
        obj.insert(QStringLiteral("cost_note"), entry.costNote);
    }
    obj.insert(QStringLiteral("notes"), entry.notes);
    return obj;
}

QJsonObject entryJson(const ModelEntry &entry, bool withInstallState, const InstallState *precomputed = nullptr)
{
    static const QHash<QString, QJsonObject> baseById = [] {
        QHash<QString, QJsonObject> map;
        for (const ModelEntry &e : catalogEntries()) {
            map.insert(e.id, entryBaseJson(e));
        }
        return map;
    }();
    QJsonObject obj = baseById.value(entry.id); // COW copy
    if (entry.cloud) {
        obj.insert(QStringLiteral("api_key_present"), !qEnvironmentVariable(entry.apiKeyEnv.toUtf8().constData()).isEmpty());
    }
    if (withInstallState) {
        if (entry.cloud) {
            obj.insert(QStringLiteral("installed"), false);
            obj.insert(QStringLiteral("install_state"), QStringLiteral("cloud"));
        } else if (entry.sizeMb == 0 && entry.downloadUrl.isEmpty()) {
            // Classical/external backend: nothing to install here; the
            // capability tool probes the binary at run time.
            obj.insert(QStringLiteral("installed"), false);
            obj.insert(QStringLiteral("install_state"), QStringLiteral("no_download_needed"));
        } else {
            const InstallState state = precomputed ? *precomputed : installState(entry);
            obj.insert(QStringLiteral("installed"), state.installed);
            obj.insert(QStringLiteral("install_state"),
                       state.archiveOnly ? QStringLiteral("archive_needs_extract")
                                         : (state.installed ? QStringLiteral("installed") : QStringLiteral("not_installed")));
            if (state.installed) {
                obj.insert(QStringLiteral("path"), state.path);
                obj.insert(QStringLiteral("disk_bytes"), static_cast<qint64>(state.bytes));
            }
        }
    }
    return obj;
}

ToolResult codedError(const QString &code, const QString &message, QJsonObject extra = {})
{
    extra.insert(QStringLiteral("code"), code);
    return ToolResult::error(message, extra);
}

ToolResult unknownModel(const QString &id)
{
    QJsonArray ids;
    for (const ModelEntry &entry : catalogEntries()) {
        ids.append(entry.id);
    }
    QJsonObject extra;
    extra.insert(QStringLiteral("known_model_ids"), ids);
    return codedError(QStringLiteral("unknown_model"),
                      QStringLiteral("No AI model with id '%1' in the catalog. Call ai_models action \"catalog\" (optionally with \"capability\") "
                                     "to list valid ids; ids are exact, e.g. \"whisper-cpp-base\".")
                          .arg(id),
                      extra);
}

QString requireModelId(const QJsonObject &args, const QString &action, ToolResult &error)
{
    const QString id = args.value(QStringLiteral("model_id")).toString().trimmed();
    if (id.isEmpty()) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("ai_models action \"%1\" needs \"model_id\" (an id from ai_models action \"catalog\", e.g. \"whisper-cpp-base\").").arg(action));
    }
    return id;
}

bool capabilityFilterOk(const QJsonObject &args, QString &capability, ToolResult &error)
{
    capability = args.value(QStringLiteral("capability")).toString().trimmed();
    if (!capability.isEmpty() && !capabilities().contains(capability)) {
        error = codedError(QStringLiteral("invalid_argument"),
                           QStringLiteral("Unknown capability '%1'. Valid capabilities: %2.").arg(capability, capabilities().join(QStringLiteral(", "))));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- actions

ToolResult catalogAction(const QJsonObject &args)
{
    QString capability;
    ToolResult error;
    if (!capabilityFilterOk(args, capability, error)) {
        return error;
    }
    const bool localOnly = args.value(QStringLiteral("local_only")).toBool(false);
    const QHash<QString, InstallState> installed = scanInstalled();
    QJsonArray models;
    for (const ModelEntry &entry : catalogEntries()) {
        if (!capability.isEmpty() && entry.capability != capability) {
            continue;
        }
        if (localOnly && entry.cloud) {
            continue;
        }
        const InstallState state = installed.value(entry.id);
        models.append(entryJson(entry, true, &state));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("catalog"));
    out.insert(QStringLiteral("cloud_requires_opt_in"), true);
    out.insert(QStringLiteral("models"), models);
    out.insert(QStringLiteral("count"), int(models.size()));
    out.insert(QStringLiteral("capabilities"), QJsonArray::fromStringList(capabilities()));
    out.insert(QStringLiteral("models_root"), aiModelsRootDir());
    out.insert(QStringLiteral("legacy_installs"), legacyInstalls());
    out.insert(QStringLiteral("note"),
               QStringLiteral("Local models first; cloud entries are opt-in only (allow_cloud + API key) and cost money per use. Sizes are approximate. "
                              "downloadable=false means no verified direct download URL yet: download will fail honestly with manual install steps "
                              "until the Phase 14 downloader lands."));
    return ToolResult::ok(out);
}

ToolResult listAction(const QJsonObject &args)
{
    QString capability;
    ToolResult error;
    if (!capabilityFilterOk(args, capability, error)) {
        return error;
    }
    const QHash<QString, InstallState> installed = scanInstalled();
    QJsonArray models;
    qint64 totalBytes = 0;
    for (const ModelEntry &entry : catalogEntries()) {
        if (entry.cloud || (!capability.isEmpty() && entry.capability != capability)) {
            continue;
        }
        const InstallState state = installed.value(entry.id);
        if (!state.installed) {
            continue;
        }
        totalBytes += state.bytes;
        models.append(entryJson(entry, true, &state));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("list"));
    out.insert(QStringLiteral("cloud_requires_opt_in"), true);
    out.insert(QStringLiteral("models"), models);
    out.insert(QStringLiteral("count"), int(models.size()));
    out.insert(QStringLiteral("disk_bytes"), static_cast<qint64>(totalBytes));
    out.insert(QStringLiteral("models_root"), aiModelsRootDir());
    out.insert(QStringLiteral("legacy_installs"), legacyInstalls());
    if (models.isEmpty()) {
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("No mcplive-managed AI models installed yet. Call ai_models action \"catalog\" to see what can be downloaded, "
                                  "then action \"download\" {model_id}. Legacy Kdenlive installs (if any) are in legacy_installs."));
    }
    return ToolResult::ok(out);
}

ToolResult statusAction(const QJsonObject &args)
{
    const QString id = args.value(QStringLiteral("model_id")).toString().trimmed();
    if (!id.isEmpty()) {
        const ModelEntry *entry = findEntry(id);
        if (!entry) {
            return unknownModel(id);
        }
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("status"));
        out.insert(QStringLiteral("model"), entryJson(*entry, true));
        out.insert(QStringLiteral("models_root"), aiModelsRootDir());
        return ToolResult::ok(out);
    }
    int installed = 0;
    int downloadable = 0;
    qint64 totalBytes = 0;
    const QHash<QString, InstallState> installedStates = scanInstalled();
    QJsonObject byCapability;
    for (const ModelEntry &entry : catalogEntries()) {
        QJsonObject cap = byCapability.value(entry.capability).toObject();
        cap.insert(QStringLiteral("catalog"), cap.value(QStringLiteral("catalog")).toInt(0) + 1);
        if (!entry.cloud && !entry.downloadUrl.isEmpty()) {
            ++downloadable;
        }
        if (!entry.cloud) {
            const InstallState state = installedStates.value(entry.id);
            if (state.installed) {
                ++installed;
                totalBytes += state.bytes;
                cap.insert(QStringLiteral("installed"), cap.value(QStringLiteral("installed")).toInt(0) + 1);
            }
        }
        byCapability.insert(entry.capability, cap);
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("status"));
    out.insert(QStringLiteral("catalog_count"), int(catalogEntries().size()));
    out.insert(QStringLiteral("installed_count"), installed);
    out.insert(QStringLiteral("downloadable_count"), downloadable);
    out.insert(QStringLiteral("disk_bytes"), static_cast<qint64>(totalBytes));
    out.insert(QStringLiteral("by_capability"), byCapability);
    out.insert(QStringLiteral("models_root"), aiModelsRootDir());
    out.insert(QStringLiteral("legacy_installs"), legacyInstalls());
    return ToolResult::ok(out);
}

// --------------------------------------------------------------- download
//
// One QNetworkAccessManager on the GUI thread (handlers already run
// there). Each download is a JobRegistry job: progress from the reply,
// cancel aborts the reply, the payload lands in <id>/<file>.part and
// is renamed only after a complete, size-checked transfer. A failed
// or cancelled download never leaves a file that installState() would
// count as installed.

QNetworkAccessManager *networkManager()
{
    static QNetworkAccessManager *manager = new QNetworkAccessManager();
    return manager;
}

struct DownloadState {
    QString jobId;
    QString modelId;
    QString partPath;
    QString finalPath;
    QPointer<QNetworkReply> reply;
    std::shared_ptr<QFile> file;
    qint64 received = 0;
    qint64 maxBytes = 0; // catalog size bound, enforced while streaming
    bool writeFailed = false;
    std::atomic<bool> cancelled{false}; // cancel callback may run off-thread
    qint64 bytesWritten = 0; // streaming cap accounting
    bool overflow = false;
};

ToolResult downloadAction(const QJsonObject &args)
{
    ToolResult error;
    const QString id = requireModelId(args, QStringLiteral("download"), error);
    if (id.isEmpty()) {
        return error;
    }
    const ModelEntry *entry = findEntry(id);
    if (!entry) {
        return unknownModel(id);
    }
    if (entry->cloud) {
        QJsonObject extra;
        extra.insert(QStringLiteral("model"), entryJson(*entry, true));
        if (!args.value(QStringLiteral("allow_cloud")).toBool(false)) {
            return codedError(QStringLiteral("cloud_opt_in_required"),
                              QStringLiteral("'%1' is a cloud service, not a downloadable model. It costs money (%2) and sends data off this machine. "
                                             "Prefer a local model for capability \"%3\" (ai_models catalog). To use the cloud entry anyway, the user must "
                                             "opt in explicitly: repeat with allow_cloud=true and set %4 in the environment.")
                                  .arg(entry->id, entry->costNote, entry->capability, entry->apiKeyEnv),
                              extra);
        }
        return codedError(QStringLiteral("nothing_to_download"),
                          QStringLiteral("'%1' is a cloud service: there is nothing to download. Set %2 and use the ai_%3 tool with allow_cloud; "
                                         "cost: %4")
                              .arg(entry->id, entry->apiKeyEnv, entry->capability, entry->costNote),
                          extra);
    }
    if (args.value(QStringLiteral("dry_run")).toBool(false)) {
        QJsonObject plan;
        plan.insert(QStringLiteral("tool"), QStringLiteral("ai_models"));
        plan.insert(QStringLiteral("action"), QStringLiteral("download"));
        plan.insert(QStringLiteral("model_id"), entry->id);
        plan.insert(QStringLiteral("backend"), entry->backend);
        plan.insert(QStringLiteral("downloadable"), !entry->downloadUrl.isEmpty());
        plan.insert(QStringLiteral("size_mb_approx"), static_cast<qint64>(entry->sizeMb));
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("download"));
        out.insert(QStringLiteral("dry_run"), true);
        out.insert(QStringLiteral("plan"), plan);
        out.insert(QStringLiteral("cloud_requires_opt_in"), true);
        out.insert(QStringLiteral("hint"),
                   QStringLiteral("Dry run: nothing was downloaded. Repeat without dry_run to start the download job."));
        return ToolResult::ok(out);
    }
    const InstallState existing = installState(*entry);
    if (existing.installed && !args.value(QStringLiteral("force")).toBool(false)) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("download"));
        out.insert(QStringLiteral("model"), entryJson(*entry, true, &existing));
        out.insert(QStringLiteral("already_installed"), true);
        out.insert(QStringLiteral("hint"), QStringLiteral("Already installed; pass force=true to download again (replaces the current files)."));
        return ToolResult::ok(out);
    }

    QJsonObject detail;
    detail.insert(QStringLiteral("model_id"), entry->id);
    detail.insert(QStringLiteral("capability"), entry->capability);
    detail.insert(QStringLiteral("size_mb_approx"), static_cast<qint64>(entry->sizeMb));
    if (!entry->downloadUrl.isEmpty()) {
        detail.insert(QStringLiteral("download_url"), entry->downloadUrl);
    }

    if (entry->downloadUrl.isEmpty()) {
        // Honest failure through the same job surface: the job exists,
        // is terminal-failed, and teaches the manual path. Never fake
        // progress or a completed download (Phase 14 gap).
        const QString jobId = JobRegistry::instance().create(QStringLiteral("ai-model-download"), detail);
        const QString message = QStringLiteral("No verified direct download URL for '%1' yet, so nothing was downloaded. Install it manually into %2 "
                                               "(backend: %3; %4), or wait for the Phase 14 model downloader. Then ai_models action \"status\" {model_id:\"%1\"} "
                                               "will report it installed.")
                                    .arg(entry->id, modelDir(entry->id), entry->backend, entry->notes);
        QJsonObject result;
        result.insert(QStringLiteral("code"), QStringLiteral("download_unavailable"));
        result.insert(QStringLiteral("model_id"), entry->id);
        result.insert(QStringLiteral("manual_install_dir"), modelDir(entry->id));
        JobRegistry::instance().fail(jobId, message, result);
        QJsonObject extra;
        extra.insert(QStringLiteral("job_id"), jobId);
        extra.insert(QStringLiteral("model"), entryJson(*entry, true));
        return codedError(QStringLiteral("download_unavailable"), message, extra);
    }

    // One in-flight download per model: two replies writing the same
    // .part file would corrupt each other. findActive scans under the
    // registry lock; list() copied every job (JSON detail/result
    // included) just to answer this.
    if (const QString activeId = JobRegistry::instance().findActive(QStringLiteral("ai-model-download"), QStringLiteral("model_id"), entry->id);
        !activeId.isEmpty()) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("download"));
        out.insert(QStringLiteral("job_id"), activeId);
        out.insert(QStringLiteral("already_downloading"), true);
        out.insert(QStringLiteral("hint"), QStringLiteral("A download of this model is already running; poll jobs action \"status\" {job_id} instead of starting another."));
        return ToolResult::ok(out);
    }

    const QUrl url(entry->downloadUrl);
    const QString fileName = url.fileName();
    // a14: catalog URLs are compile-time constants today, but pin
    // scheme/host/name anyway so a future catalog edit (or a
    // compromised mirror entry) cannot silently turn this into an
    // arbitrary-host fetcher writing a hostile file name. Redirects
    // from these hosts to their CDNs remain https-only via
    // NoLessSafeRedirectPolicy below; there is no checksum in the
    // catalog yet, so integrity still rests on TLS + host pinning.
    static const QStringList catalogHosts = {QStringLiteral("huggingface.co"), QStringLiteral("alphacephei.com"),
                                             QStringLiteral("dl.fbaipublicfiles.com"), QStringLiteral("github.com")};
    if (!url.isValid() || fileName.isEmpty() || QFileInfo(fileName).fileName() != fileName ||
        url.scheme() != QLatin1String("https") || !catalogHosts.contains(url.host().toLower()) ||
        !url.userInfo().isEmpty() || (url.port() != -1 && url.port() != 443)) {
        return codedError(QStringLiteral("download_unavailable"),
                          QStringLiteral("Catalog download URL for '%1' is malformed or not on the pinned https host list (%2); nothing was downloaded. This is a catalog bug: report it.")
                              .arg(entry->id, entry->downloadUrl));
    }
    QDir dir(modelDir(entry->id));
    if (!dir.mkpath(QStringLiteral("."))) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Cannot create model directory %1. Check permissions / MCPLIVE_AI_MODELS_DIR and retry.").arg(dir.absolutePath()));
    }
    if (QFileInfo(dir.absolutePath()).isSymLink()) {
        // A symlinked model dir would make download write, and
        // remove delete recursively, wherever the link points.
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Model directory %1 is a symlink; refusing to download through it. Replace it with a real directory and retry.")
                              .arg(dir.absolutePath()));
    }

    auto state = std::make_shared<DownloadState>();
    state->modelId = entry->id;
    state->finalPath = dir.absoluteFilePath(fileName);
    state->partPath = state->finalPath + QStringLiteral(".part");
    // Bound the transfer by the catalog size (generous headroom for
    // approximate sizes): a compromised/misbehaving host must not
    // fill the disk. Unknown size still gets a hard ceiling.
    state->maxBytes = entry->sizeMb > 0 ? (entry->sizeMb * 4 + 256) * 1024LL * 1024LL : 8LL * 1024 * 1024 * 1024;
    if (QFileInfo(state->partPath).isSymLink()) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Partial file %1 is a symlink; refusing to write through it. Remove the link and retry.").arg(state->partPath));
    }
    state->file = std::make_shared<QFile>(state->partPath);
    if (!state->file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Cannot open %1 for writing: %2").arg(state->partPath, state->file->errorString()));
    }

    // Cancel callback may run on the jobs-tool thread (GUI thread in
    // practice); abort via queued invocation so the reply is only
    // touched on its own thread.
    const QString jobId = JobRegistry::instance().create(QStringLiteral("ai-model-download"), detail, [state]() {
        state->cancelled.store(true);
        if (state->reply) {
            QMetaObject::invokeMethod(state->reply.data(), [state]() {
                if (state->reply) {
                    state->reply->abort();
                }
            }, Qt::QueuedConnection);
        }
    });
    state->jobId = jobId;
    JobRegistry::instance().markRunning(jobId, QStringLiteral("Downloading %1 (~%2 MB) from %3").arg(entry->id).arg(entry->sizeMb).arg(url.host()));

    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setTransferTimeout(60000); // stall guard, like models download
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("mcplive-ai-models"));
    QNetworkReply *reply = networkManager()->get(request);
    state->reply = reply;
    // Larger read buffer = fewer readyRead wakeups on the GUI thread
    // for multi-hundred-MB models (a18).
    reply->setReadBufferSize(1024 * 1024);

    // Inactivity watchdog + write/size guards: a stalled or endless
    // body must not pin the job or fill the disk.
    auto *watchdog = new QTimer(reply);
    watchdog->setSingleShot(true);
    QObject::connect(watchdog, &QTimer::timeout, reply, [reply]() { reply->abort(); });
    watchdog->start(120000);
    // Drain through a fixed buffer instead of a fresh readAll()
    // allocation per chunk (a18), preserving the size/write guards.
    const auto drainReply = [state, reply]() {
        thread_local char buffer[256 * 1024];
        qint64 n = 0;
        while ((n = reply->read(buffer, sizeof(buffer))) > 0) {
            state->received += n;
            if (state->received > state->maxBytes) {
                state->writeFailed = true;
                reply->abort(); // finished handler discards the .part
                return;
            }
            if (state->file->write(buffer, n) != n) {
                // Disk full: fail instead of "completing" truncated.
                state->writeFailed = true;
                reply->abort();
                return;
            }
        }
        const qint64 expected = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        if ((expected > 0 && state->file->size() > expected) || state->file->size() > qint64(64) * 1024 * 1024 * 1024) {
            state->writeFailed = true;
            reply->abort();
        }
    };
    QObject::connect(reply, &QNetworkReply::readyRead, reply, [watchdog, drainReply]() {
        watchdog->start(120000);
        drainReply();
    });
    // downloadProgress fires per network chunk; report on whole-MB
    // change (the message granularity) or completion (a18).
    auto lastReportedMb = std::make_shared<qint64>(-1);
    QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [state, lastReportedMb](qint64 received, qint64 total) {
        if (total <= 0) {
            return;
        }
        const qint64 mb = received / 1048576;
        if (mb == *lastReportedMb && received < total) {
            return;
        }
        *lastReportedMb = mb;
        JobRegistry::instance().updateProgress(state->jobId, double(received) / double(total),
                                               QStringLiteral("Downloading %1: %2 / %3 MB").arg(state->modelId).arg(mb).arg(total / 1048576));
    });
    QObject::connect(reply, &QNetworkReply::finished, reply, [state, reply, drainReply]() {
        if (!state->writeFailed && reply->error() == QNetworkReply::NoError) {
            drainReply();
        } else {
            reply->readAll();
        }
        state->file->close();
        const auto discardPart = [state]() { QFile::remove(state->partPath); };
        if (state->cancelled.load()) {
            discardPart();
            QString cancelError;
            JobRegistry::instance().cancel(state->jobId, cancelError); // no-op if already cancelled via jobs tool
            reply->deleteLater();
            return;
        }
        // Checked before OperationCanceledError: our own abort() for
        // a size/write failure also surfaces as that error, and must
        // fail the job, not masquerade as a user cancel.
        if (state->writeFailed) {
            discardPart();
            JobRegistry::instance().fail(state->jobId,
                                         QStringLiteral("Download of '%1' was stopped (exceeded the expected size bound or the disk filled up). "
                                                        "Nothing was installed; free space and retry ai_models action \"download\" {model_id:\"%1\"}.")
                                             .arg(state->modelId));
            reply->deleteLater();
            return;
        }
        if (reply->error() == QNetworkReply::OperationCanceledError) {
            discardPart();
            QString cancelError;
            JobRegistry::instance().cancel(state->jobId, cancelError); // no-op if already cancelled via jobs tool
            reply->deleteLater();
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            discardPart();
            JobRegistry::instance().fail(state->jobId,
                                         QStringLiteral("Download of '%1' failed: %2. Nothing was installed; check the network and retry "
                                                        "ai_models action \"download\" {model_id:\"%1\"}.")
                                             .arg(state->modelId, reply->errorString()));
            reply->deleteLater();
            return;
        }
        const qint64 expected = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        const qint64 actual = QFileInfo(state->partPath).size();
        if (actual <= 0 || (expected > 0 && actual != expected)) {
            discardPart();
            JobRegistry::instance().fail(state->jobId,
                                         QStringLiteral("Download of '%1' was incomplete (%2 of %3 bytes). Nothing was installed; retry the download.")
                                             .arg(state->modelId)
                                             .arg(actual)
                                             .arg(expected));
            reply->deleteLater();
            return;
        }
        QFile::remove(state->finalPath);
        if (!QFile::rename(state->partPath, state->finalPath)) {
            discardPart();
            JobRegistry::instance().fail(state->jobId,
                                         QStringLiteral("Downloaded '%1' but could not move it into place at %2. Nothing was installed; check permissions and retry.")
                                             .arg(state->modelId, state->finalPath));
            reply->deleteLater();
            return;
        }
        QJsonObject result;
        result.insert(QStringLiteral("model_id"), state->modelId);
        result.insert(QStringLiteral("path"), state->finalPath);
        result.insert(QStringLiteral("disk_bytes"), static_cast<qint64>(actual));
        const bool archive = state->finalPath.endsWith(QLatin1String(".zip"));
        if (archive) {
            result.insert(QStringLiteral("needs_extract"), true);
        }
        JobRegistry::instance().complete(state->jobId, result,
                                         archive ? QStringLiteral("Downloaded %1 (archive: extract it in its model folder before use)").arg(state->modelId)
                                                 : QStringLiteral("Downloaded %1").arg(state->modelId));
        reply->deleteLater();
    });

    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("download"));
    out.insert(QStringLiteral("job_id"), jobId);
    out.insert(QStringLiteral("model"), entryJson(*entry, true));
    out.insert(QStringLiteral("hint"),
               QStringLiteral("Poll jobs action \"status\" {job_id} (or ai_models status) until done; cancel via jobs action \"cancel\". "
                              "The model counts as installed only after the job completes."));
    return ToolResult::ok(out);
}

ToolResult removeAction(const QJsonObject &args)
{
    ToolResult error;
    const QString id = requireModelId(args, QStringLiteral("remove"), error);
    if (id.isEmpty()) {
        return error;
    }
    const ModelEntry *entry = findEntry(id);
    if (!entry) {
        return unknownModel(id);
    }
    if (entry->cloud) {
        return codedError(QStringLiteral("nothing_to_remove"),
                          QStringLiteral("'%1' is a cloud service; there is no local model to remove. Unset %2 to disable it.").arg(entry->id, entry->apiKeyEnv));
    }
    const QString activeDownload = JobRegistry::instance().findActive(QStringLiteral("ai-model-download"), QStringLiteral("model_id"), entry->id);
    if (!activeDownload.isEmpty()) {
        return codedError(QStringLiteral("already_downloading"),
                          QStringLiteral("Model '%1' is downloading (%2); cancel it via jobs action \"cancel\" before removing, so the writer does not race the delete.").arg(entry->id, activeDownload));
    }
    const InstallState state = installState(*entry);
    if (!state.installed) {
        QJsonObject out;
        out.insert(QStringLiteral("action"), QStringLiteral("remove"));
        out.insert(QStringLiteral("model_id"), entry->id);
        out.insert(QStringLiteral("removed"), false);
        out.insert(QStringLiteral("hint"), QStringLiteral("Not installed under %1; nothing was removed. Legacy Kdenlive installs are never touched by ai_models.").arg(aiModelsRootDir()));
        return ToolResult::ok(out);
    }
    // Safety: only ever delete <root>/<catalog-id>, never a path from
    // the caller (model_id is validated against the catalog above).
    // Canonical check too: a symlinked <root>/<id> passes the lexical
    // comparison below while removeRecursively() empties the target.
    const QString canonicalRoot = QFileInfo(aiModelsRootDir()).canonicalFilePath();
    const QString canonicalTarget = QFileInfo(state.path).canonicalFilePath();
    if (canonicalRoot.isEmpty() || canonicalTarget != QDir(canonicalRoot).absoluteFilePath(entry->id) ||
        QFileInfo(state.path).isSymLink()) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Refusing to remove %1: it does not resolve inside the AI models root (symlink?). Remove it manually if that is intended.")
                              .arg(state.path));
    }
    QDir dir(state.path);
    if (QDir(aiModelsRootDir()).absoluteFilePath(entry->id) != dir.absolutePath() || !dir.removeRecursively()) {
        return codedError(QStringLiteral("io_error"),
                          QStringLiteral("Could not remove %1. Close anything using the model, check permissions, and retry.").arg(state.path));
    }
    QJsonObject out;
    out.insert(QStringLiteral("action"), QStringLiteral("remove"));
    out.insert(QStringLiteral("model_id"), entry->id);
    out.insert(QStringLiteral("removed"), true);
    out.insert(QStringLiteral("freed_bytes"), static_cast<qint64>(state.bytes));
    out.insert(QStringLiteral("path"), state.path);
    return ToolResult::ok(out);
}

ToolResult aiModelsHandler(const QJsonObject &args)
{
    const QString action = args.value(QStringLiteral("action")).toString();
    if (action == QLatin1String("catalog")) {
        return catalogAction(args);
    }
    if (action == QLatin1String("list")) {
        return listAction(args);
    }
    if (action == QLatin1String("status")) {
        return statusAction(args);
    }
    if (action == QLatin1String("download")) {
        return downloadAction(args);
    }
    if (action == QLatin1String("remove")) {
        return removeAction(args);
    }
    return codedError(QStringLiteral("invalid_argument"),
                      QStringLiteral("Unknown ai_models action '%1'. Valid actions: \"catalog\" {capability?, local_only?}, \"list\" {capability?}, "
                                     "\"status\" {model_id?}, \"download\" {model_id, allow_cloud?, force?}, \"remove\" {model_id} (destructive, confirm_token flow).")
                          .arg(action));
}

QJsonObject stringProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("string"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject boolProp(const QString &description)
{
    QJsonObject prop;
    prop.insert(QStringLiteral("type"), QStringLiteral("boolean"));
    prop.insert(QStringLiteral("description"), description);
    return prop;
}

QJsonObject enumProp(const QStringList &values, const QString &description)
{
    QJsonObject prop = stringProp(description);
    prop.insert(QStringLiteral("enum"), QJsonArray::fromStringList(values));
    return prop;
}

} // namespace

QString aiModelsRootDir()
{
    // Called per modelDir() (36x per catalog action before the scan
    // rework, still per download/remove/status): cache keyed by the
    // env override so tests/tools that change it still take effect.
    static QString cachedEnv;
    static QString cachedRoot;
    const QString overrideDir = qEnvironmentVariable("MCPLIVE_AI_MODELS_DIR").trimmed();
    if (!cachedRoot.isEmpty() && overrideDir == cachedEnv) {
        return cachedRoot;
    }
    cachedEnv = overrideDir;
    cachedRoot = !overrideDir.isEmpty()
        ? QDir(overrideDir).absolutePath()
        : QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).absoluteFilePath(QStringLiteral("mcplive-ai-models"));
    return cachedRoot;
}

bool aiModelInstalled(const QString &modelId, QString *pathOut)
{
    const ModelEntry *entry = findEntry(modelId);
    if (!entry || entry->cloud) {
        return false;
    }
    const InstallState state = installState(*entry);
    if (state.installed && pathOut) {
        *pathOut = state.path; // also for archiveOnly: caller checks the return value
    }
    return state.installed && !state.archiveOnly;
}

QJsonArray aiModelCatalog()
{
    // COW copy of the cached array; only the dynamic api_key_present
    // flags of cloud entries are refreshed per call.
    static const QJsonArray cached = [] {
        QJsonArray out;
        for (const ModelEntry &entry : catalogEntries()) {
            out.append(entryJson(entry, false));
        }
        return out;
    }();
    QJsonArray out = cached;
    int index = 0;
    for (const ModelEntry &entry : catalogEntries()) {
        if (entry.cloud) {
            QJsonObject obj = out.at(index).toObject();
            obj.insert(QStringLiteral("api_key_present"), !qEnvironmentVariable(entry.apiKeyEnv.toUtf8().constData()).isEmpty());
            out.replace(index, obj);
        }
        ++index;
    }
    return out;
}

void registerAiModelTools(ToolRegistry &registry)
{
    QJsonObject properties;
    properties.insert(QStringLiteral("action"),
                      enumProp({QStringLiteral("catalog"), QStringLiteral("list"), QStringLiteral("status"), QStringLiteral("download"), QStringLiteral("remove")},
                               QStringLiteral("catalog: all known models (capability/local_only filters) with size/license/hardware/local-or-cloud/backend and "
                                              "installed state. list: installed only. status: one model_id or a summary. download: async job via JobRegistry "
                                              "(poll jobs status). remove: delete a downloaded model (destructive, confirm_token flow).")));
    properties.insert(QStringLiteral("capability"),
                      enumProp(capabilities(), QStringLiteral("catalog/list filter: only models for this capability.")));
    properties.insert(QStringLiteral("model_id"),
                      stringProp(QStringLiteral("Catalog id, e.g. \"whisper-cpp-base\" (status/download/remove). Discover ids via action \"catalog\".")));
    properties.insert(QStringLiteral("local_only"),
                      boolProp(QStringLiteral("catalog only: hide cloud entries. Local is always preferred; cloud is opt-in and paid.")));
    properties.insert(QStringLiteral("allow_cloud"),
                      boolProp(QStringLiteral("download only: explicit user opt-in for a cloud entry. Without it cloud entries are refused; with it there "
                                              "is still nothing to download (set the api_key_env instead).")));
    properties.insert(QStringLiteral("dry_run"),
                      boolProp(QStringLiteral("download only: return the download plan and download nothing (succeeds even when no "
                                              "download source is available).")));
    properties.insert(QStringLiteral("force"),
                      boolProp(QStringLiteral("download only: re-download even when already installed (replaces current files).")));
    properties.insert(QStringLiteral("confirm_token"),
                      stringProp(QStringLiteral("Confirmation token from a previous confirmation_required error (remove). Repeat the identical call with it.")));

    QJsonObject inputSchema;
    inputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    inputSchema.insert(QStringLiteral("properties"), properties);
    inputSchema.insert(QStringLiteral("required"), QJsonArray{QStringLiteral("action")});
    inputSchema.insert(QStringLiteral("additionalProperties"), false);

    QJsonObject outputSchema;
    outputSchema.insert(QStringLiteral("type"), QStringLiteral("object"));
    outputSchema.insert(QStringLiteral("additionalProperties"), true);

    QJsonObject annotations;
    annotations.insert(QStringLiteral("readOnlyHint"), false); // download/remove mutate disk
    annotations.insert(QStringLiteral("destructiveHint"), true); // remove
    annotations.insert(QStringLiteral("idempotentHint"), false);
    annotations.insert(QStringLiteral("openWorldHint"), true); // download reaches the network

    ToolDef def;
    def.name = QStringLiteral("ai_models");
    def.title = QStringLiteral("AI model catalog");
    def.description = QStringLiteral("Catalog core for Phase 15 AI capabilities (translate, voice, matting, upscale, stabilize, detect, silence, separate, "
                                     "denoise, colorize, interpolate, generate, semantic-search, transcribe). action \"catalog\" lists models with approximate size, "
                                     "license, minimum hardware, local/cloud and backend, local first; cloud entries are opt-in only, paid, and name their API-key "
                                     "env var. \"list\"/\"status\" report what is actually installed (including legacy Kdenlive Whisper/Vosk/SAM2 folders). "
                                     "\"download\" {model_id} starts an async ai-model-download job (poll/cancel via jobs); models without a verified direct URL fail "
                                     "honestly with manual install steps instead of pretending. \"remove\" {model_id} deletes a downloaded model (destructive, "
                                     "confirm_token flow; legacy installs untouched). Running a capability is the matching ai_* tool (transcribe for transcription).");
    def.inputSchema = inputSchema;
    def.outputSchema = outputSchema;
    def.annotations = annotations;
    def.handler = [](const QJsonObject &args) {
        ToolResult error;
        if (!checkPermission(QStringLiteral("ai_models"), args, error)) {
            auditLog(QStringLiteral("ai_models"), args, false);
            return error;
        }
        ToolResult result = aiModelsHandler(args);
        auditLog(QStringLiteral("ai_models"), args, !result.isError);
        return result;
    };
    registry.addTool(def);
}

} // namespace Mcp
