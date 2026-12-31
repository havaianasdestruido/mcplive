/*
    SPDX-FileCopyrightText: 2026 mcplive contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "prompts.h"

#include <QHash>
#include <QJsonValue>
#include <QStringList>

namespace Mcp
{
namespace
{

// Every prompt opens with the same safety contract so hosts that only
// surface the first message still get it.
const QString &safetyContract()
{
    static const QString contract = QStringLiteral(
        "Safety contract for every step: inspect before mutating "
        "(app_status, project, timeline_get, bin_list); plan each mutation "
        "with dry_run=true first and show the plan; apply with "
        "expected_revision from the last read; destructive actions need "
        "the confirm_token flow (or elicitation) - never bypass it; every "
        "mutation is one named undo step, so verify with preview_frame / "
        "contact_sheet and qc_report after applying, and use history undo "
        "instead of trying to hand-repair a bad edit. Time is integer "
        "frames at the project fps. IDs come from tool results "
        "(clip:/bin:/track:/sequence:/effect:/composition:), never invent "
        "them; on stale_id or revision_conflict, re-read and retry once.");
    return contract;
}

struct PromptTemplate {
    PromptDef def;
    QString body; // {{argument}} placeholders, substituted at get time
};

PromptArgument arg(const char *name, const char *description, bool required = false)
{
    return {QString::fromLatin1(name), QString::fromLatin1(description), required};
}

const std::vector<PromptTemplate> &templates()
{
    static const std::vector<PromptTemplate> all = {
        {{QStringLiteral("rough_cut"), QStringLiteral("Rough cut"),
           QStringLiteral("Assemble a first cut from bin media toward a target duration and style."),
           {arg("goal", "What the cut should communicate / story beat order", true), arg("target_duration", "Target duration, e.g. 60s or 1500 frames"), arg("style", "Pacing/style notes, e.g. fast cuts, documentary")}},
          QStringLiteral("Build a rough cut. Goal: {{goal}}. Target duration: {{target_duration}}. Style: {{style}}.\n1. Inspect: app_status, project, bin_list, sequences, timeline_get. If the bin is empty, ask for media paths and bin_import them (allowed roots apply).\n2. Analyze: media_analyze the candidate clips (scenes/silence) and use contact_sheet to see the shots before choosing.\n3. Plan: propose the shot order with in/out frames and total duration; prefer edit_workflow action=rough_cut with dry_run=true when segments are known, otherwise plan clip_insert calls. Show the plan and wait for confirmation.\n4. Apply: edit_workflow/clip_insert with expected_revision; keep it one undo step per batch (timeline_batch for multi-clip assembly).\n5. Verify: timeline_get, contact_sheet over the cut, preview_frame at each cut point that matters, then qc_report. Report duration vs target and anything you skipped.")},
        {{QStringLiteral("remove_silences_and_fillers"), QStringLiteral("Remove silences and fillers"),
           QStringLiteral("Tighten speech by cutting silences (and filler words when a transcript exists)."),
           {arg("aggressiveness", "gentle|balanced|aggressive (default balanced)"), arg("min_silence_frames", "Minimum silence length to cut, in frames"), arg("keep_handles_frames", "Frames of handle to keep around speech")}},
          QStringLiteral("Remove silences and filler words. Aggressiveness: {{aggressiveness}}. Minimum silence: {{min_silence_frames}} frames. Handles: {{keep_handles_frames}} frames.\n1. Inspect: timeline_get + clip_get on speech clips; media_analyze action=silence for the exact silent ranges. Filler-word removal needs a transcript: if none exists, say so (transcription is a Phase 6 job) and do silences only.\n2. Plan: edit_workflow action=remove_silences with dry_run=true; report how many cuts, frames saved, and the tightest joins.\n3. Confirm, then apply with expected_revision. Never cut inside a word: keep the handles.\n4. Verify: waveform over the edited range, preview_frame at a few joins, qc_report (audio gaps/clipping). Offer history undo if the pacing feels rushed.")},
        {{QStringLiteral("captions_workflow"), QStringLiteral("Captions workflow"),
           QStringLiteral("Import or build captions, review timing/text, then style them."),
           {arg("source", "SRT/WebVTT path to import, or 'manual' to add cues by hand"), arg("language", "Caption language, e.g. pt-BR"), arg("style", "Style notes: font, size, colors, position")}},
          QStringLiteral("Run the captions workflow. Source: {{source}}. Language: {{language}}. Style: {{style}}.\n1. Inspect: subtitles action=list (existing cues/styles) and timeline_get for duration/fps.\n2. Get cues in: subtitles action=import for an SRT/WebVTT file; action=add/update/remove for manual fixes. Transcription from audio is Phase 6 (subtitles from_transcription errors honestly) - if the user has no caption file, say that and offer manual cues.\n3. Review: list cues, check overlaps, reading speed (chars per second), line breaks; fix with update, dry_run first for bulk changes.\n4. Style: subtitles action=style per the notes; preview_frame on a captioned frame to check legibility/safe areas.\n5. Verify: export SRT (action=export) as a backup artifact and qc_report; report cue count and any timing you changed.")},
        {{QStringLiteral("vertical_reframe"), QStringLiteral("Vertical reframe 9:16"),
           QStringLiteral("Reframe the edit for vertical delivery with safe areas."),
           {arg("target", "Target size/aspect, default 1080x1920 (9:16)"), arg("focus", "What must stay in frame, e.g. faces, product, captions")}},
          QStringLiteral("Reframe vertically. Target: {{target}}. Must stay in frame: {{focus}}.\n1. Inspect: project (profile), timeline_get, preview_frame/contact_sheet to see current framing and where the subject sits.\n2. Plan: per clip, choose crop vs scale-and-pad; use effect_edit set_transform for position/scale. Check effects_catalog for the exact transform parameters before guessing. Dry-run the plan and show before/after preview_frame stills.\n3. Confirm, then apply (one undo step per clip or timeline_batch). Keep captions/titles inside vertical safe areas - move title_edit/subtitles style if they collide with platform UI zones.\n4. Verify: contact_sheet of the reframed timeline, preview_frame at the widest shots, qc_report. Note any clip where the subject leaves frame.")},
        {{QStringLiteral("qc_before_export"), QStringLiteral("QC before export"),
           QStringLiteral("Run quality checks and fix what they flag before rendering."),
           {arg("delivery", "Delivery target, e.g. YouTube 1080p, vertical short, archive master")}},
          QStringLiteral("QC this timeline before export. Delivery: {{delivery}}.\n1. Inspect: app_status, project, timeline_get, bin_list (missing/offline media?).\n2. Run qc_report and read every finding: gaps, black frames, clipping/silence, loudness (audio_edit loudness_measure), subtitle overlaps, offline media.\n3. Fix in order of severity, dry_run first: media_relink for offline clips, audio_edit set_volume/loudness_adjust for levels, clip_trim/move for gaps. Confirm destructive fixes.\n4. Re-run qc_report until clean or only accepted warnings remain; preview_frame the first/middle/last frames.\n5. Report: findings fixed, warnings accepted and why, loudness vs delivery target. Do not start a render unless asked (render is Phase 6).")},
        {{QStringLiteral("relink_missing_media"), QStringLiteral("Relink missing media"),
           QStringLiteral("Find and relink offline clips without guessing ambiguous matches."),
           {arg("search_folder", "Folder to search for the missing files by name")}},
          QStringLiteral("Relink missing media. Search folder: {{search_folder}}.\n1. Inspect: bin_list + timeline_get to list offline/missing clips and their expected file names.\n2. Plan: media_relink with all_missing=true and search_folder (dry_run first). Ambiguous same-name matches come back unresolved by design - never guess; present candidates and ask.\n3. Apply confirmed relinks with expected_revision; single clips via media_relink bin_id + path/search_folder.\n4. Verify: bin_list shows clips online, preview_frame on a relinked clip, qc_report for remaining offline media. Report relinked vs still-missing counts.")},
        {{QStringLiteral("trailer_from_shots"), QStringLiteral("Trailer from shots"),
           QStringLiteral("Pick the strongest shots and build a short trailer structure."),
           {arg("duration", "Trailer duration, e.g. 30s"), arg("tone", "Tone, e.g. epic, funny, suspense"), arg("must_include", "Shots/moments that must appear")}},
          QStringLiteral("Build a trailer. Duration: {{duration}}. Tone: {{tone}}. Must include: {{must_include}}.\n1. Inspect: bin_list, media_analyze (scenes/beats) and contact_sheet to survey shots; timeline_get if cutting from an existing edit.\n2. Plan the structure (hook -> build -> peak -> title/end card) with shot list and frames; title_edit create for the end card (editable title, not an image). Dry-run via edit_workflow rough_cut or planned clip_insert/timeline_batch; show the plan.\n3. Confirm and apply; transitions via transition_edit add_mix/add_composition sparingly, keyframes for punch-ins.\n4. Verify: contact_sheet + preview_frame at hook/peak/end card, waveform for music beats, qc_report. Report final duration and structure.")},
        {{QStringLiteral("explain_timeline"), QStringLiteral("Explain timeline"),
           QStringLiteral("Summarize the current edit for human review. Read-only."),
           {arg("audience", "Who the summary is for, e.g. client, editor, producer"), arg("detail", "brief|detailed (default brief)")}},
          QStringLiteral("Explain this timeline for {{audience}} at {{detail}} detail. This is read-only: do not mutate anything.\n1. Inspect: app_status, project, sequences, timeline_get (paginate if large), bin_list, subtitles list, guides.\n2. Look: contact_sheet for the visual story, preview_frame where a moment needs describing, waveform/qc_report for audio/QC state.\n3. Summarize: structure and duration, what happens per section (frames/timecodes), titles/captions state, audio/loudness state, missing media or QC warnings, and open questions for the human. Cite clip ids and frame ranges so they can find each moment.")},
    };
    return all;
}

QString substitute(const QString &body, const PromptDef &def, const QJsonObject &arguments)
{
    // Single pass over the body (was one full QString::replace scan per
    // argument, each rebuilding its "{{name}}" needle). A replacement
    // that itself contains "{{other}}" is no longer re-substituted.
    QString out;
    out.reserve(body.size() + 128);
    const QStringView view(body);
    qsizetype pos = 0;
    while (true) {
        const qsizetype open = body.indexOf(QLatin1String("{{"), pos);
        if (open < 0) {
            break;
        }
        const qsizetype close = body.indexOf(QLatin1String("}}"), open + 2);
        if (close < 0) {
            break;
        }
        const QStringView name = view.mid(open + 2, close - open - 2);
        const PromptArgument *argument = nullptr;
        for (const PromptArgument &candidate : def.arguments) {
            if (candidate.name == name) {
                argument = &candidate;
                break;
            }
        }
        if (argument == nullptr) {
            out.append(view.mid(pos, close + 2 - pos)); // unknown: verbatim
            pos = close + 2;
            continue;
        }
        out.append(view.mid(pos, open - pos));
        const QJsonValue value = arguments.value(argument->name);
        QString replacement = value.isString() ? value.toString() : QString();
        if (replacement.isEmpty() && !value.isUndefined() && !value.isNull() && !value.isString()) {
            replacement = value.isBool() ? (value.toBool() ? QStringLiteral("true") : QStringLiteral("false"))
                                         : QString::number(value.toDouble());
        }
        if (replacement.isEmpty()) {
            replacement = QStringLiteral("(not specified - ask or use a sensible default and state it)");
        }
        out.append(replacement);
        pos = close + 2;
    }
    out.append(view.mid(pos));
    return out;
}

} // namespace

const std::vector<PromptDef> &allPrompts()
{
    static const std::vector<PromptDef> defs = [] {
        std::vector<PromptDef> out;
        for (const PromptTemplate &entry : templates()) {
            out.push_back(entry.def);
        }
        return out;
    }();
    return defs;
}

QJsonObject promptDefinitionJson(const PromptDef &def)
{
    // The catalog is static; prompts/list rebuilt every definition
    // (name/title/description + one object per argument) on each call.
    // Cache by name and hand out implicitly-shared copies.
    static QHash<QString, QJsonObject> cache;
    const auto cached = cache.constFind(def.name);
    if (cached != cache.constEnd()) {
        return cached.value();
    }
    QJsonArray arguments;
    for (const PromptArgument &argument : def.arguments) {
        QJsonObject entry;
        entry.insert(QStringLiteral("name"), argument.name);
        entry.insert(QStringLiteral("description"), argument.description);
        entry.insert(QStringLiteral("required"), argument.required);
        arguments.append(entry);
    }
    QJsonObject json;
    json.insert(QStringLiteral("name"), def.name);
    json.insert(QStringLiteral("title"), def.title);
    json.insert(QStringLiteral("description"), def.description);
    json.insert(QStringLiteral("arguments"), arguments);
    cache.insert(def.name, json);
    return json;
}

bool promptGetResult(const QString &name, const QJsonObject &arguments, QJsonObject &result, QString &error)
{
    // prompts/get bypasses the tool-argument validator, so it needs its
    // own caps: without them one argument could inline megabytes of
    // client text into the returned prompt (message cap is 16 MiB).
    constexpr int kMaxArgumentChars = 16384;
    for (const PromptTemplate &entry : templates()) {
        if (entry.def.name != name) {
            continue;
        }
        for (auto it = arguments.constBegin(); it != arguments.constEnd(); ++it) {
            bool known = false;
            for (const PromptArgument &argument : entry.def.arguments) {
                known = known || argument.name == it.key();
            }
            if (!known) {
                QStringList allowed;
                for (const PromptArgument &argument : entry.def.arguments) {
                    allowed.append(argument.name);
                }
                error = QStringLiteral("Unknown argument '%1' for prompt '%2'. Call prompts/list; allowed arguments: %3.")
                            .arg(it.key().left(64), name, allowed.join(QStringLiteral(", ")));
                return false;
            }
        }
        for (const PromptArgument &argument : entry.def.arguments) {
            const QJsonValue value = arguments.value(argument.name);
            if (value.isUndefined() || value.isNull()) {
                if (argument.required) {
                    error = QStringLiteral("Missing required argument '%1' for prompt '%2': %3")
                                .arg(argument.name, name, argument.description);
                    return false;
                }
                continue;
            }
            // MCP prompt arguments are strings; an object/array/number
            // used to be silently replaced with "(not specified)".
            if (!value.isString()) {
                error = QStringLiteral("Argument '%1' for prompt '%2' must be a string: %3")
                            .arg(argument.name, name, argument.description);
                return false;
            }
            const QString text = value.toString();
            if (text.size() > kMaxArgumentChars) {
                error = QStringLiteral("Argument '%1' for prompt '%2' is too long: %3 characters (limit %4). "
                                       "Summarize it and retry.")
                            .arg(argument.name, name)
                            .arg(text.size())
                            .arg(kMaxArgumentChars);
                return false;
            }
            for (qsizetype i = 0; i < text.size(); ++i) {
                if (text.at(i).isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate()) {
                    ++i;
                } else if (text.at(i).isSurrogate()) {
                    error = QStringLiteral("Argument '%1' for prompt '%2' contains invalid Unicode (lone surrogate).")
                                .arg(argument.name, name);
                    return false;
                }
            }
            if (argument.required && text.trimmed().isEmpty()) {
                error = QStringLiteral("Missing required argument '%1' for prompt '%2': %3")
                            .arg(argument.name, name, argument.description);
                return false;
            }
        }
        QJsonObject message;
        message.insert(QStringLiteral("role"), QStringLiteral("user"));
        QJsonObject content;
        content.insert(QStringLiteral("type"), QStringLiteral("text"));
        content.insert(QStringLiteral("text"),
                       QString(safetyContract() + QStringLiteral("\n\n") + substitute(entry.body, entry.def, arguments)));
        message.insert(QStringLiteral("content"), content);
        result = QJsonObject();
        result.insert(QStringLiteral("description"), entry.def.description);
        result.insert(QStringLiteral("messages"), QJsonArray{message});
        return true;
    }
    QStringList names;
    for (const PromptDef &def : allPrompts()) {
        names.append(def.name);
    }
    error = QStringLiteral("Unknown prompt: %1. Call prompts/list; available: %2.").arg(name, names.join(QStringLiteral(", ")));
    return false;
}

} // namespace Mcp
