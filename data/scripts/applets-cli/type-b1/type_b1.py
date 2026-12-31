#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Applets tipo B (Fase 23) — geram projeto .kdenlive editável.

Tipo B = applet que não mexe num projeto aberto: ele CRIA um arquivo
``.kdenlive`` novo, pronto para abrir no Kdenlive/mcplive e continuar
editando na mão. Dois applets nesta frente:

1. ``legenda`` — legenda automática: transcreve com o backend que estiver
   instalado (openai-whisper, faster-whisper, whisper.cpp ou Vosk) OU usa
   um ``.srt``/``.vtt`` de entrada (``--srt``). Gera o projeto com a faixa
   de legenda NATIVA do Kdenlive: arquivo ``<projeto>.kdenlive.ass`` ao
   lado do projeto + filtro ``avfilter.subtitles`` na sequência +
   ``subtitlesList`` nas propriedades da sequência (o mesmo formato que
   ``SubtitleModel``/``KdenliveDoc::subTitlePath`` salvam). Também grava um
   ``.srt`` de revisão ao lado. Sem backend e sem ``--srt``: NÃO inventa
   legenda — sai com código 3 e explica como instalar/fornecer o SRT.

2. ``cortes`` — cortes por cena: detecta mudanças de cena com ffmpeg
   (``select='gt(scene,TH)'``) ou usa cortes manuais (``--cuts``) e gera o
   projeto com um clipe por cena já cortado na timeline (V1 + A1, com
   guias nos pontos de corte).

Mais: ``check`` (quais backends existem nesta máquina) e ``validar``
(valida o XML/estrutura de um .kdenlive gerado).

Pensado para agente fraco: um comando só, sem interativo, ``--json`` em
tudo (um objeto JSON em stdout, inclusive nos erros), códigos de saída
fixos e exemplos prontos no ``--help``. Só biblioteca padrão; ffmpeg/
ffprobe são usados para sondar a mídia e detectar cenas.

Códigos de saída: 0 ok · 2 uso/entrada inválida · 3 sem backend de
transcrição · 4 backend/ffmpeg falhou · 5 validação falhou.

Exemplos:
    python3 type_b1.py check --json
    python3 type_b1.py legenda --input video.mp4 --srt video.srt --output projeto.kdenlive --json
    python3 type_b1.py legenda --input video.mp4 --output projeto.kdenlive --language pt --json
    python3 type_b1.py cortes  --input video.mp4 --output projeto.kdenlive --threshold 0.4 --json
    python3 type_b1.py cortes  --input video.mp4 --output projeto.kdenlive --cuts 2.5,5.0 --json
    python3 type_b1.py validar --project projeto.kdenlive --json
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
import xml.etree.ElementTree as ET
from fractions import Fraction

VERSION = "1.0.0"
EXIT_OK, EXIT_USAGE, EXIT_NO_BACKEND, EXIT_FAILED, EXIT_INVALID = 0, 2, 3, 4, 5

INSTALL_HINT = (
    "Nenhum backend de transcrição utilizável nesta máquina e nenhum --srt foi passado. "
    "Opções: (1) pip install openai-whisper; (2) pip install faster-whisper; "
    "(3) instalar o whisper.cpp (binário whisper-cli) e passar --model-path ggml-*.bin; "
    "(4) pip install vosk e passar --vosk-model <pasta do modelo>; "
    "(5) gerar/fornecer um .srt e passar --srt arquivo.srt. Nenhuma legenda foi inventada."
)


# ---------------------------------------------------------------------------
# Utilidades de tempo / SRT / ASS
# ---------------------------------------------------------------------------

def mlt_time(seconds: float) -> str:
    """Segundos -> 'HH:MM:SS.mmm' (formato de tempo do MLT/Kdenlive)."""
    ms = max(0, int(round(seconds * 1000)))
    h, ms = divmod(ms, 3600000)
    m, ms = divmod(ms, 60000)
    s, ms = divmod(ms, 1000)
    return f"{h:02d}:{m:02d}:{s:02d}.{ms:03d}"


def parse_mlt_time(text: str) -> float:
    m = re.match(r"(?:(\d+):)?(\d+):(\d+)(?:[.,](\d+))?$", (text or "").strip())
    if not m:
        raise ValueError(f"tempo inválido: {text!r}")
    h, mi, s, frac = m.groups()
    return int(h or 0) * 3600 + int(mi) * 60 + int(s) + (float("0." + frac) if frac else 0.0)


def srt_time(seconds: float) -> str:
    return mlt_time(seconds).replace(".", ",")


def ass_time(seconds: float) -> str:
    cs = max(0, int(round(seconds * 100)))
    h, cs = divmod(cs, 360000)
    m, cs = divmod(cs, 6000)
    s, cs = divmod(cs, 100)
    return f"{h}:{m:02d}:{s:02d}.{cs:02d}"


_TAG_RE = re.compile(r"<[^>]+>|\{\\[^}]*\}")


def parse_srt(text: str) -> list[dict]:
    """Parseia SRT (e VTT simples). Retorna [{start,end,text}] ordenado.

    Tolerante: BOM, CRLF, '.' ou ',' nos milissegundos, tags HTML/ASS
    removidas do texto. Blocos sem timestamp válido são ignorados.
    """
    text = text.lstrip("\ufeff").replace("\r\n", "\n").replace("\r", "\n")
    cues = []
    for block in re.split(r"\n\s*\n", text):
        lines = [ln.strip() for ln in block.strip().split("\n") if ln.strip()]
        if not lines or lines[0].upper().startswith("WEBVTT"):
            lines = lines[1:] if lines else []
            if not lines:
                continue
        ts = None
        for i, ln in enumerate(lines):
            m = re.search(
                r"(\d+:\d{2}:\d{2}[.,]\d{1,3}|\d{1,2}:\d{2}[.,]\d{1,3})\s*-->\s*"
                r"(\d+:\d{2}:\d{2}[.,]\d{1,3}|\d{1,2}:\d{2}[.,]\d{1,3})", ln)
            if m:
                def _t(v):
                    parts = v.replace(",", ".").split(":")
                    if len(parts) == 2:
                        parts = ["0"] + parts
                    if int(parts[1]) >= 60 or float(parts[2]) >= 60:
                        return None  # 00:99:00 não é timestamp válido
                    return int(parts[0]) * 3600 + int(parts[1]) * 60 + float(parts[2])
                ts = (_t(m.group(1)), _t(m.group(2)))
                if ts[0] is None or ts[1] is None:
                    ts = None
                    break
                lines = lines[i + 1:]
                break
        if ts is None:
            continue
        body = _TAG_RE.sub("", "\n".join(lines)).strip()
        if body and ts[1] > ts[0]:
            cues.append({"start": round(ts[0], 3), "end": round(ts[1], 3), "text": body})
    cues.sort(key=lambda c: (c["start"], c["end"]))
    return cues


def write_srt(cues: list[dict], path: str) -> None:
    with open(path, "w", encoding="utf-8") as fh:
        for i, c in enumerate(cues, 1):
            fh.write(f"{i}\n{srt_time(c['start'])} --> {srt_time(c['end'])}\n{c['text']}\n\n")


def write_ass(cues: list[dict], path: str, width: int, height: int, title: str) -> None:
    """Escreve o .ass no formato que o SubtitleModel do Kdenlive salva/lê.

    É ESTE arquivo (``<projeto>.kdenlive.ass``) que a faixa de legenda da
    timeline edita: abrir o projeto e editar a legenda na GUI regrava ele.
    """
    font_size = max(12, height // 18)
    margin_v = max(10, height // 27)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("[Script Info]\n; Script generated by mcplive type-b1 applet\n")
        fh.write(f"Title: {str(title).replace(chr(13), ' ').replace(chr(10), ' ')}\nScriptType: v4.00+\n")
        fh.write(f"PlayResX: {width}\nPlayResY: {height}\n")
        fh.write("WrapStyle: 0\nScaledBorderAndShadow: yes\n\n")
        fh.write("[Kdenlive Extradata]\nMaxLayer: 0\nDefaultStyles: Default\n\n")
        fh.write("[V4+ Styles]\nFormat: Name, Fontname, Fontsize, PrimaryColour, "
                 "SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, "
                 "StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, "
                 "Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n")
        fh.write(f"Style: Default,Arial,{font_size},&H00FFFFFF,&H000000FF,&H00000000,"
                 f"&H00000000,0,0,0,0,100,100,0,0,1,3,0,2,10,10,{margin_v},1\n\n")
        fh.write("[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, "
                 "MarginR, MarginV, Effect, Text\n")
        for c in cues:
            body = c["text"].replace("\n", "\\N")
            end = max(c["end"], c["start"] + 0.01)  # ASS só tem centésimos
            fh.write(f"Dialogue: 0,{ass_time(c['start'])},{ass_time(end)},"
                     f"Default,,0,0,0,,{body}\n")


def parse_ass_dialogues(path: str) -> list[dict]:
    cues = []
    with open(path, encoding="utf-8", errors="replace") as fh:
        for ln in fh:
            if not ln.startswith("Dialogue:"):
                continue
            parts = ln[len("Dialogue:"):].strip().split(",", 9)
            if len(parts) < 10:
                continue
            def _t(v):
                h, m, s = v.strip().split(":")
                return int(h) * 3600 + int(m) * 60 + float(s)
            try:
                cues.append({"start": _t(parts[1]), "end": _t(parts[2]),
                             "text": parts[9].replace("\\N", "\n").strip()})
            except ValueError:
                continue
    return cues


# ---------------------------------------------------------------------------
# Sonda de mídia (ffprobe) e detecção de cena (ffmpeg)
# ---------------------------------------------------------------------------

def probe_media(path: str) -> dict:
    """Duração/fps/dimensões/faixas via ffprobe; defaults honestos sem ele."""
    info = {"duration": 0.0, "width": 1920, "height": 1080,
            "fps_num": 25, "fps_den": 1, "has_video": True, "has_audio": True,
            "probed": False}
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        return info
    try:
        out = subprocess.run(
            [ffprobe, "-v", "error", "-show_streams", "-show_format",
             "-of", "json", path],
            capture_output=True, text=True, timeout=120)
        data = json.loads(out.stdout or "{}")
    except (subprocess.SubprocessError, json.JSONDecodeError):
        return info
    streams = data.get("streams", [])
    video = next((s for s in streams if s.get("codec_type") == "video"), None)
    audio = next((s for s in streams if s.get("codec_type") == "audio"), None)
    info["has_video"] = video is not None
    info["has_audio"] = audio is not None
    fmt_dur = (data.get("format") or {}).get("duration")
    durs = [float(s["duration"]) for s in streams if s.get("duration")]
    if fmt_dur:
        durs.append(float(fmt_dur))
    if durs:
        info["duration"] = max(durs)
    if video:
        info["width"] = int(video.get("width") or info["width"])
        info["height"] = int(video.get("height") or info["height"])
        rate = video.get("avg_frame_rate") or video.get("r_frame_rate") or "25/1"
        try:
            frac = Fraction(rate)
            if frac > 0:
                info["fps_num"], info["fps_den"] = frac.numerator, frac.denominator
        except (ValueError, ZeroDivisionError):
            pass
    info["probed"] = bool(streams)
    return info


def detect_scene_cuts(path: str, threshold: float) -> list[float]:
    """Pontos de corte (segundos) via ffmpeg select gt(scene,TH)+showinfo."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg não encontrado no PATH (necessário para cortes por cena)")
    proc = subprocess.run(
        [ffmpeg, "-hide_banner", "-i", path,
         "-filter:v", f"select='gt(scene,{threshold})',showinfo",
         "-f", "null", "-"],
        capture_output=True, text=True, timeout=3600)
    if proc.returncode != 0 and "pts_time" not in proc.stderr:
        tail = "\n".join(proc.stderr.strip().splitlines()[-5:])
        raise RuntimeError(f"ffmpeg falhou na detecção de cenas: {tail}")
    cuts = []
    for m in re.finditer(r"pts_time:([0-9]+(?:\.[0-9]+)?)", proc.stderr):
        t = float(m.group(1))
        if t > 0.05:
            cuts.append(round(t, 3))
    return sorted(set(cuts))


def cuts_to_scenes(cuts: list[float], duration: float, min_scene: float) -> list[dict]:
    """Cortes -> cenas [{start,end}], fundindo cenas curtas demais."""
    points = [0.0] + [c for c in cuts if 0 < c < duration] + [duration]
    scenes = []
    for a, b in zip(points, points[1:]):
        if scenes and (b - a) < min_scene:
            scenes[-1]["end"] = b  # funde a cena curta na anterior
        elif scenes and (a - scenes[-1]["start"]) < min_scene and len(points) > 2:
            scenes[-1]["end"] = b
        else:
            scenes.append({"start": a, "end": b})
    if len(scenes) > 1 and (scenes[-1]["end"] - scenes[-1]["start"]) < min_scene:
        scenes[-2]["end"] = scenes[-1]["end"]
        scenes.pop()
    return [{"start": round(s["start"], 3), "end": round(s["end"], 3)} for s in scenes]


# ---------------------------------------------------------------------------
# Backends de transcrição (detecção honesta, import tardio)
# ---------------------------------------------------------------------------

def check_backends(model_path: str = "", vosk_model: str = "") -> list[dict]:
    backends = []
    for name, module, hint in (
            ("openai-whisper", "whisper", "pip install openai-whisper"),
            ("faster-whisper", "faster_whisper", "pip install faster-whisper"),
            ("vosk", "vosk", "pip install vosk (+ --vosk-model <pasta>)")):
        found = importlib.util.find_spec(module) is not None
        entry = {"backend": name, "available": found, "install": hint}
        if name == "vosk" and found and not vosk_model:
            entry["available"] = False
            entry["reason"] = "módulo presente, mas falta --vosk-model <pasta do modelo>"
        backends.append(entry)
    binary = shutil.which("whisper-cli") or shutil.which("whisper-cpp")
    entry = {"backend": "whisper.cpp", "available": bool(binary and model_path
             and os.path.isfile(model_path)),
             "binary": binary,
             "install": "instalar whisper.cpp e passar --model-path ggml-*.bin"}
    if binary and not entry["available"]:
        entry["reason"] = "binário presente, mas falta --model-path válido (ggml-*.bin)"
    backends.insert(2, entry)  # ordem: openai, faster, whisper.cpp, vosk
    return backends


def _segments_to_cues(segments) -> list[dict]:
    cues = []
    for seg in segments:
        text = str(seg.get("text", "")).strip()
        start, end = float(seg["start"]), float(seg["end"])
        if text and end > start:
            cues.append({"start": round(start, 3), "end": round(end, 3), "text": text})
    return cues


def transcribe(path: str, backend: str, model: str, language: str,
               model_path: str, vosk_model: str) -> tuple[list[dict], str]:
    """Transcreve com o backend pedido ('auto' = primeiro disponível)."""
    available = {b["backend"]: b["available"]
                 for b in check_backends(model_path, vosk_model)}
    order = ["openai-whisper", "faster-whisper", "whisper.cpp", "vosk"]
    chosen = next((b for b in order if available.get(b)), None) \
        if backend == "auto" else backend
    if not chosen or not available.get(chosen):
        raise LookupError(INSTALL_HINT)

    if chosen == "openai-whisper":
        import whisper  # import tardio: só existe se instalado
        result = whisper.load_model(model).transcribe(
            path, language=language or None, task="transcribe")
        return _segments_to_cues(result.get("segments", [])), chosen

    if chosen == "faster-whisper":
        from faster_whisper import WhisperModel
        segments, _info = WhisperModel(model).transcribe(
            path, language=language or None)
        return _segments_to_cues(
            [{"start": s.start, "end": s.end, "text": s.text} for s in segments]), chosen

    if chosen == "whisper.cpp":
        ffmpeg = shutil.which("ffmpeg")
        if not ffmpeg:
            raise RuntimeError("whisper.cpp precisa de ffmpeg para extrair WAV 16 kHz")
        with tempfile.TemporaryDirectory() as tmp:
            wav = os.path.join(tmp, "audio.wav")
            subprocess.run([ffmpeg, "-y", "-v", "error", "-i", path,
                            "-ar", "16000", "-ac", "1", wav],
                           check=True, capture_output=True, text=True, timeout=3600)
            binary = shutil.which("whisper-cli") or shutil.which("whisper-cpp")
            cmd = [binary, "-m", model_path, "-f", wav, "-osrt",
                   "-of", os.path.join(tmp, "out")]
            if language:
                cmd += ["-l", language]
            subprocess.run(cmd, check=True, capture_output=True, text=True, timeout=3600)
            with open(os.path.join(tmp, "out.srt"), encoding="utf-8") as fh:
                return parse_srt(fh.read()), chosen

    # vosk
    import wave
    from vosk import KaldiRecognizer, Model
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("vosk precisa de ffmpeg para extrair WAV 16 kHz")
    with tempfile.TemporaryDirectory() as tmp:
        wav_path = os.path.join(tmp, "audio.wav")
        subprocess.run([ffmpeg, "-y", "-v", "error", "-i", path,
                        "-ar", "16000", "-ac", "1", wav_path],
                       check=True, capture_output=True, text=True, timeout=3600)
        recognizer = KaldiRecognizer(Model(vosk_model), 16000)
        recognizer.SetWords(True)
        cues, start = [], None
        with wave.open(wav_path, "rb") as wf:
            while True:
                data = wf.readframes(4000)
                if not data:
                    break
                if recognizer.AcceptWaveform(data):
                    res = json.loads(recognizer.Result())
                    words = res.get("result", [])
                    if words and res.get("text"):
                        cues.append({"start": words[0]["start"],
                                     "end": words[-1]["end"], "text": res["text"]})
            res = json.loads(recognizer.FinalResult())
            words = res.get("result", [])
            if words and res.get("text"):
                cues.append({"start": words[0]["start"],
                             "end": words[-1]["end"], "text": res["text"]})
        return _segments_to_cues(cues), chosen


# ---------------------------------------------------------------------------
# Construção do projeto .kdenlive (estrutura espelhada de projeto real)
# ---------------------------------------------------------------------------

def _prop(parent, name, value=""):
    el = ET.SubElement(parent, "property", {"name": name})
    el.text = str(value)
    return el


def _file_hash(path: str) -> str:
    h = hashlib.md5()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_project(media_path: str, output: str, segments: list[dict],
                  cues: list[dict] | None, sequence_name: str,
                  guides: list[dict] | None = None) -> dict:
    """Grava o .kdenlive (+ .ass se houver legendas). Retorna metadados.

    ``segments`` = clipes da timeline [{start,end}] em segundos da mídia
    original, colocados em sequência (sem buracos) em V1 e A1.
    """
    info = probe_media(media_path)
    duration = info["duration"] or max((s["end"] for s in segments), default=0.0)
    fps = info["fps_num"] / info["fps_den"]
    total_frames = max(1, int(round(sum(s["end"] - s["start"] for s in segments) * fps)))
    out_dir = os.path.dirname(os.path.abspath(output))
    os.makedirs(out_dir, exist_ok=True)
    try:
        resource = os.path.relpath(os.path.abspath(media_path), out_dir)
    except ValueError:
        resource = os.path.abspath(media_path)
    seq_uuid = "{%s}" % uuid.uuid4()
    clip_uuid = "{%s}" % uuid.uuid4()
    clip_id = 4
    length_frames = max(1, int(round(duration * fps)))

    def frame_time(frame: int) -> str:
        return mlt_time(frame / fps)

    def seg_frames(seg):
        a = int(round(seg["start"] * fps))
        b = max(a, int(round(seg["end"] * fps)) - 1)  # out é inclusivo no MLT
        return a, b

    root = ET.Element("mlt", {"LC_NUMERIC": "C", "producer": "main_bin",
                              "version": "7.42.0"})
    ET.SubElement(root, "profile", {
        "colorspace": "709",
        "description": f"{info['width']}x{info['height']} {fps:g} fps (type-b1)",
        "display_aspect_den": str(info["height"] // _gcd(info["width"], info["height"])),
        "display_aspect_num": str(info["width"] // _gcd(info["width"], info["height"])),
        "frame_rate_den": str(info["fps_den"]), "frame_rate_num": str(info["fps_num"]),
        "height": str(info["height"]), "progressive": "1",
        "sample_aspect_den": "1", "sample_aspect_num": "1",
        "width": str(info["width"])})

    # Fundo preto (track 0 da sequência, como nos projetos reais)
    black = ET.SubElement(root, "producer", {
        "id": "producer0", "in": frame_time(0), "out": frame_time(total_frames - 1)})
    for k, v in [("length", "2147483647"), ("eof", "continue"), ("resource", "black"),
                 ("aspect_ratio", "1"), ("mlt_service", "color"),
                 ("kdenlive:playlistid", "black_track"), ("mlt_image_format", "rgba"),
                 ("set.test_audio", "0")]:
        _prop(black, k, v)

    clip_type = 3 if (info["has_video"] and info["has_audio"]) else (2 if info["has_video"] else 1)

    def make_chain(chain_id, service):
        chain = ET.SubElement(root, "chain", {
            "id": chain_id, "out": frame_time(length_frames - 1)})
        for k, v in [("length", length_frames), ("eof", "pause"),
                     ("resource", resource), ("mlt_service", service),
                     ("seekable", "1"),
                     ("audio_index", "0" if info["has_audio"] else "-1"),
                     ("video_index", "0" if info["has_video"] else "-1"),
                     ("kdenlive:folderid", "-1"), ("kdenlive:id", clip_id),
                     ("kdenlive:control_uuid", clip_uuid),
                     ("kdenlive:clip_type", clip_type),
                     ("kdenlive:file_size", os.path.getsize(media_path)),
                     ("kdenlive:file_hash", _file_hash(media_path)),
                     ("xml", "was here"), ("mute_on_pause", "0"),
                     ("set.test_audio", "0")]:
            _prop(chain, k, v)
        return chain

    make_chain("chain0", "avformat-novalidate")  # clipe da timeline

    def make_track(tractor_id, playlist_a, playlist_b, audio: bool):
        playlist = ET.SubElement(root, "playlist", {"id": playlist_a})
        if audio:
            _prop(playlist, "kdenlive:audio_track", "1")
        for seg in segments:
            a, b = seg_frames(seg)
            entry = ET.SubElement(playlist, "entry", {
                "in": frame_time(a), "out": frame_time(b), "producer": "chain0"})
            _prop(entry, "kdenlive:id", clip_id)
        blank = ET.SubElement(root, "playlist", {"id": playlist_b})
        if audio:
            _prop(blank, "kdenlive:audio_track", "1")
        tractor = ET.SubElement(root, "tractor", {
            "id": tractor_id, "in": frame_time(0),
            "out": frame_time(total_frames - 1)})
        if audio:
            _prop(tractor, "kdenlive:audio_track", "1")
        for k, v in [("kdenlive:trackheight", "100"), ("kdenlive:timeline_active", "1"),
                     ("kdenlive:collapsed", "0"), ("kdenlive:thumbs_format", ""),
                     ("kdenlive:audio_rec", "")]:
            _prop(tractor, k, v)
        hide = "video" if audio else "audio"
        ET.SubElement(tractor, "track", {"hide": hide, "producer": playlist_a})
        ET.SubElement(tractor, "track", {"hide": hide, "producer": playlist_b})
        return tractor

    make_track("tractor0", "playlist0", "playlist1", audio=True)   # A1
    make_track("tractor1", "playlist2", "playlist3", audio=False)  # V1

    # Sequência (timeline)
    seq = ET.SubElement(root, "tractor", {
        "id": seq_uuid, "in": frame_time(0), "out": frame_time(total_frames - 1)})
    guide_list = [{"pos": int(round(g["pos"] * fps)), "comment": g["comment"],
                   "type": 0} for g in (guides or [])]
    seq_props = [
        ("kdenlive:uuid", seq_uuid), ("kdenlive:clipname", sequence_name),
        ("kdenlive:sequenceproperties.hasAudio", "1" if info["has_audio"] else "0"),
        ("kdenlive:sequenceproperties.hasVideo", "1" if info["has_video"] else "0"),
        ("kdenlive:sequenceproperties.activeTrack", "1"),
        ("kdenlive:sequenceproperties.tracksCount", "2"),
        ("kdenlive:sequenceproperties.documentuuid", seq_uuid),
        ("kdenlive:control_uuid", seq_uuid),
        ("kdenlive:duration", mlt_time(total_frames / fps)),
        ("kdenlive:maxduration", total_frames), ("kdenlive:producer_type", "17"),
        ("kdenlive:id", "3"), ("kdenlive:clip_type", "0"),
        ("kdenlive:file_size", "0"), ("kdenlive:folderid", "2"),
        ("kdenlive:sequenceproperties.audioTarget", "0"),
        ("kdenlive:sequenceproperties.tracks", "2"),
        ("kdenlive:sequenceproperties.verticalzoom", "1"),
        ("kdenlive:sequenceproperties.videoTarget", "1"),
        ("kdenlive:sequenceproperties.zonein", "0"),
        ("kdenlive:sequenceproperties.zoneout", "75"),
        ("kdenlive:sequenceproperties.zoom", "8"),
        ("kdenlive:sequenceproperties.groups", "[\n]\n"),
        ("kdenlive:sequenceproperties.guides", json.dumps(guide_list, indent=4)),
    ]
    ass_path = None
    if cues:
        ass_path = os.path.abspath(output) + ".ass"  # convenção subTitlePath()
        write_ass(cues, ass_path, info["width"], info["height"], sequence_name)
        seq_props.append(("kdenlive:sequenceproperties.subtitlesList", json.dumps(
            [{"id": 0, "name": "Subtitles", "file": ass_path}], indent=4)))
        seq_props.append(("kdenlive:sequenceproperties.kdenlive:activeSubtitleIndex", "0"))
    for k, v in seq_props:
        _prop(seq, k, v)
    ET.SubElement(seq, "track", {"producer": "producer0"})
    ET.SubElement(seq, "track", {"producer": "tractor0"})
    ET.SubElement(seq, "track", {"producer": "tractor1"})
    for tid, service, b_track, extra in (
            ("transition0", "qtblend", "2",
             [("compositing", "0"), ("distort", "0"), ("rotate_center", "0")]),
            ("transition1", "mix", "1",
             [("duck_threshold", "0"), ("duck_attenuation", "-12"),
              ("duck_level", "0"), ("duck_fade_in", "1500"),
              ("duck_fade_out", "250"), ("prefix", ""),
              ("accepts_blanks", "1"), ("sum", "1")])):
        tr = ET.SubElement(seq, "transition", {"id": tid})
        _prop(tr, "a_track", "0")
        _prop(tr, "b_track", b_track)
        for k, v in extra:
            _prop(tr, k, v)
        _prop(tr, "mlt_service", service)
        _prop(tr, "kdenlive_id", service)
        _prop(tr, "internal_added", "237")
        _prop(tr, "always_active", "1")
    if cues:
        # Filtro de legenda da sequência (SubtitleModel::m_subtitleFilter)
        filt = ET.SubElement(seq, "filter", {"id": "filter0"})
        for k, v in [("mlt_service", "avfilter.subtitles"),
                     ("av.filename", ass_path), ("av.alpha", "1"),
                     ("internal_added", "237"), ("disable", "0")]:
            _prop(filt, k, v)

    make_chain("chain1", "avformat")  # cópia do clipe no bin (como o real)

    main_bin = ET.SubElement(root, "playlist", {"id": "main_bin"})
    doc_props = [
        ("kdenlive:folder.-1.2", "Sequences"), ("kdenlive:sequenceFolder", "2"),
        ("kdenlive:docproperties.audioChannels", "2"),
        ("kdenlive:docproperties.binsort", "0"),
        ("kdenlive:docproperties.documentid", str(int(time.time() * 1000))),
        ("kdenlive:docproperties.enableTimelineZone", "0"),
        ("kdenlive:docproperties.enableexternalproxy", "0"),
        ("kdenlive:docproperties.enableproxy", "0"),
        ("kdenlive:docproperties.externalproxyparams", ""),
        ("kdenlive:docproperties.generateimageproxy", "0"),
        ("kdenlive:docproperties.generateproxy", "0"),
        ("kdenlive:docproperties.guidesCategories", json.dumps(
            [{"color": c, "comment": f"Category {i + 1}", "index": i} for i, c in
             enumerate(["#9b59b6", "#3daee9", "#1abc9c", "#1cdc9a", "#c9ce3b",
                        "#fdbc4b", "#f39c1f", "#f47750", "#da4453"])], indent=4)),
        ("kdenlive:docproperties.kdenliveversion", "27.03.70"),
        ("kdenlive:docproperties.lastsavefolder", out_dir),
        ("kdenlive:docproperties.patchversion", "1"),
        ("kdenlive:docproperties.previewextension", ""),
        ("kdenlive:docproperties.previewparameters", ""),
        ("kdenlive:docproperties.profile", "custom"),
        ("kdenlive:docproperties.proxyextension", ""),
        ("kdenlive:docproperties.proxyimageminsize", "2000"),
        ("kdenlive:docproperties.proxyimagesize", "800"),
        ("kdenlive:docproperties.proxyminsize", "1000"),
        ("kdenlive:docproperties.proxyparams", ""),
        ("kdenlive:docproperties.proxyresize", "640"),
        ("kdenlive:docproperties.seekOffset", "30000"),
        ("kdenlive:docproperties.sessionid", "{%s}" % uuid.uuid4()),
        ("kdenlive:docproperties.storagetype", "1"),
        ("kdenlive:docproperties.tag1", "#ff0000:Red"),
        ("kdenlive:docproperties.tag2", "#00ff00:Green"),
        ("kdenlive:docproperties.tag3", "#0000ff:Blue"),
        ("kdenlive:docproperties.tag4", "#ffff00:Yellow"),
        ("kdenlive:docproperties.tag5", "#00ffff:Cyan"),
        ("kdenlive:docproperties.uuid", seq_uuid),
        ("kdenlive:docproperties.version", "1.1"),
        ("kdenlive:documentnotes", ""), ("kdenlive:documentnotesversion", "2"),
        ("kdenlive:docproperties.activetimeline", seq_uuid),
        ("xml_retain", "1"),
    ]
    for k, v in doc_props:
        _prop(main_bin, k, v)
    ET.SubElement(main_bin, "entry", {
        "in": frame_time(0), "out": frame_time(0), "producer": seq_uuid})
    ET.SubElement(main_bin, "entry", {
        "in": frame_time(0), "out": frame_time(length_frames - 1),
        "producer": "chain1"})

    project_tractor = ET.SubElement(root, "tractor", {
        "id": "tractor4", "in": frame_time(0),
        "out": frame_time(total_frames - 1)})
    _prop(project_tractor, "kdenlive:projectTractor", "1")
    ET.SubElement(project_tractor, "track", {
        "in": frame_time(0), "out": frame_time(total_frames - 1),
        "producer": seq_uuid})

    ET.indent(root, space=" ")
    tree = ET.ElementTree(root)
    tree.write(output, encoding="utf-8", xml_declaration=True)
    return {"media": info, "resource": resource, "sequence_uuid": seq_uuid,
            "ass_path": ass_path, "total_frames": total_frames, "fps": fps}


def _gcd(a: int, b: int) -> int:
    while b:
        a, b = b, a % b
    return a or 1


# ---------------------------------------------------------------------------
# Validação estrutural do projeto
# ---------------------------------------------------------------------------

def validate_project(path: str) -> dict:
    """Valida XML bem-formado + estrutura mínima que o Kdenlive espera."""
    errors, warnings = [], []
    result = {"project": os.path.abspath(path), "valid": False,
              "errors": errors, "warnings": warnings, "checks": {}}
    if not os.path.isfile(path):
        errors.append(f"projeto não encontrado: {path}")
        return result
    try:
        root = ET.parse(path).getroot()
    except ET.ParseError as exc:
        errors.append(f"XML malformado: {exc}")
        return result
    checks = result["checks"]
    checks["xml_well_formed"] = True
    if root.tag != "mlt":
        errors.append(f"raiz deveria ser <mlt>, é <{root.tag}>")
    if root.get("producer") != "main_bin":
        errors.append("atributo producer da raiz deveria ser 'main_bin'")
    ids = {}
    for el in root.iter():
        if el.get("id"):
            if el.get("id") in ids:
                errors.append(f"id duplicado: {el.get('id')}")
            ids[el.get("id")] = el
    checks["elements"] = len(ids)
    profile = root.find("profile")
    checks["profile"] = profile is not None
    if profile is None:
        errors.append("sem <profile>")
    else:
        for attr in ("width", "height", "frame_rate_num", "frame_rate_den"):
            if not re.fullmatch(r"[0-9]+", profile.get(attr) or "") or int(profile.get(attr)) <= 0:
                errors.append(f"profile.{attr} inválido: {profile.get(attr)!r}")
    checks["main_bin"] = "main_bin" in ids
    if "main_bin" not in ids:
        errors.append("sem playlist main_bin")
    sequences = [el for el in root.findall("tractor")
                 if any(p.get("name") == "kdenlive:uuid"
                        for p in el.findall("property"))]
    checks["sequences"] = len(sequences)
    if not sequences:
        errors.append("nenhuma sequência (tractor com kdenlive:uuid)")
    project_tractors = [el for el in root.findall("tractor")
                        if any(p.get("name") == "kdenlive:projectTractor"
                               for p in el.findall("property"))]
    checks["project_tractor"] = len(project_tractors) == 1
    if not project_tractors:
        errors.append("sem tractor de projeto (kdenlive:projectTractor)")

    # Referências: todo producer citado existe; todo in <= out
    refs = entries = 0
    for el in root.iter():
        if el.tag in ("entry", "track") and el.get("producer"):
            refs += 1
            if el.get("producer") not in ids:
                errors.append(f"{el.tag} cita producer inexistente: {el.get('producer')}")
        if el.tag == "entry":
            entries += 1
        if el.get("in") and el.get("out"):
            try:
                if parse_mlt_time(el.get("in")) > parse_mlt_time(el.get("out")) + 1e-9:
                    errors.append(f"in > out em <{el.tag} id={el.get('id')}>")
            except ValueError:
                errors.append(f"tempo inválido em <{el.tag} id={el.get('id')}>")
    checks["producer_refs"] = refs
    checks["entries"] = entries

    # Mídia citada existe (relativo à pasta do projeto)?
    project_dir = os.path.dirname(os.path.abspath(path))
    for el in root:
        for p in el.findall("property"):
            if p.get("name") == "resource" and p.text and p.text != "black":
                media = p.text if os.path.isabs(p.text) else os.path.join(project_dir, p.text)
                checks.setdefault("media_files", []).append(p.text)
                if not os.path.isfile(media):
                    warnings.append(f"mídia citada não encontrada: {p.text}")

    # Legendas: subtitlesList parseia, .ass existe e tem diálogos,
    # filtro avfilter.subtitles aponta para o mesmo arquivo.
    subtitle_info = []
    for seq in sequences:
        props = {p.get("name"): (p.text or "") for p in seq.findall("property")}
        raw = props.get("kdenlive:sequenceproperties.subtitlesList")
        if not raw:
            continue
        try:
            subs = json.loads(raw)
        except json.JSONDecodeError as exc:
            errors.append(f"subtitlesList não é JSON válido: {exc}")
            continue
        filters = [{p.get("name"): (p.text or "") for p in f.findall("property")}
                   for f in seq.findall("filter")]
        sub_filters = [f for f in filters
                       if f.get("mlt_service") == "avfilter.subtitles"]
        if not sub_filters:
            errors.append("sequência com subtitlesList mas sem filtro avfilter.subtitles")
        if not isinstance(subs, list) or not all(isinstance(s, dict) for s in subs):
            errors.append("subtitlesList não é uma lista de objetos")
            continue
        for sub in subs:
            ass = sub.get("file", "")
            if not os.path.isabs(ass):
                ass = os.path.join(project_dir, ass)
            item = {"name": sub.get("name"), "file": ass, "cues": 0}
            if not os.path.isfile(ass):
                errors.append(f"arquivo de legenda não encontrado: {ass}")
            else:
                cues = parse_ass_dialogues(ass)
                item["cues"] = len(cues)
                if not cues:
                    warnings.append(f"legenda sem diálogos: {ass}")
                for c in cues:
                    if c["end"] <= c["start"]:
                        errors.append(f"legenda com end<=start: {c}")
            if sub_filters and sub_filters[0].get("av.filename") not in (ass, sub.get("file")):
                warnings.append("av.filename do filtro difere do arquivo em subtitlesList")
            subtitle_info.append(item)
    checks["subtitles"] = subtitle_info
    result["valid"] = not errors
    return result


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def emit(payload: dict, as_json: bool, human: str = "") -> None:
    if as_json:
        print(json.dumps(payload, ensure_ascii=False, indent=2))
    else:
        print(human or json.dumps(payload, ensure_ascii=False, indent=2))


def fail(payload: dict, as_json: bool, code: int) -> int:
    payload.setdefault("status", "error")
    emit(payload, as_json, human=f"ERRO: {payload.get('error', payload)}")
    return code


def cmd_check(args) -> int:
    backends = check_backends(args.model_path, args.vosk_model)
    payload = {"status": "ok", "tool": "type-b1", "version": VERSION,
               "backends": backends,
               "any_backend_available": any(b["available"] for b in backends),
               "ffmpeg": shutil.which("ffmpeg"), "ffprobe": shutil.which("ffprobe")}
    human = "\n".join(
        f"{b['backend']}: {'DISPONÍVEL' if b['available'] else 'indisponível'}"
        + (f" ({b['reason']})" if b.get("reason") else f" — {b['install']}")
        for b in backends)
    emit(payload, args.json, human)
    return EXIT_OK


def _require_input(args) -> str | None:
    if not os.path.isfile(args.input):
        return f"entrada não encontrada: {args.input}"
    return None


def cmd_legenda(args) -> int:
    err = _require_input(args)
    out_abs = os.path.abspath(args.output)
    if out_abs == os.path.abspath(args.input) or \
            (args.srt and out_abs == os.path.abspath(args.srt)):
        return fail({"error": "--output não pode ser o arquivo de entrada "
                              "(destruiria a mídia/SRT)"}, args.json, EXIT_USAGE)
    if err:
        return fail({"error": err}, args.json, EXIT_USAGE)
    cues, source = None, None
    if args.srt:
        if not os.path.isfile(args.srt):
            return fail({"error": f"SRT não encontrado: {args.srt}"},
                        args.json, EXIT_USAGE)
        with open(args.srt, encoding="utf-8", errors="replace") as fh:
            cues = parse_srt(fh.read())
        source = f"srt:{args.srt}"
        if not cues:
            return fail({"error": f"nenhuma legenda válida em {args.srt}"},
                        args.json, EXIT_USAGE)
    else:
        try:
            cues, backend = transcribe(args.input, args.backend, args.model,
                                       args.language, args.model_path,
                                       args.vosk_model)
            source = f"backend:{backend}"
        except LookupError as exc:
            return fail({"status": "blocked", "error": str(exc),
                         "backends": check_backends(args.model_path, args.vosk_model),
                         "next_step": "instale um backend ou passe --srt arquivo.srt"},
                        args.json, EXIT_NO_BACKEND)
        except Exception as exc:  # backend existe mas falhou
            return fail({"error": f"transcrição falhou: {exc}"},
                        args.json, EXIT_FAILED)
        if not cues:
            return fail({"error": "transcrição não produziu segmentos"},
                        args.json, EXIT_FAILED)

    info = probe_media(args.input)
    duration = info["duration"] or cues[-1]["end"]
    warnings = []
    if any(cues[i]["start"] < cues[i - 1]["end"] for i in range(1, len(cues))):
        warnings.append("legendas sobrepostas no tempo (mantidas como estão)")
    if info["duration"] and cues[-1]["end"] > info["duration"] + 0.001:
        warnings.append(f"última legenda termina em {cues[-1]['end']}s, "
                        f"além da duração da mídia ({info['duration']}s)")
    meta = build_project(args.input, args.output,
                         [{"start": 0.0, "end": duration}], cues,
                         sequence_name=args.name or "Legenda automática")
    srt_review = os.path.splitext(os.path.abspath(args.output))[0] + ".srt"
    if args.srt and os.path.abspath(args.srt) == srt_review:
        warnings.append("SRT de revisão é o próprio SRT de entrada; "
                        "não foi sobrescrito")
    else:
        write_srt(cues, srt_review)
    validation = validate_project(args.output)
    payload = {"status": "ok" if validation["valid"] else "invalid",
               "applet": "legenda", "source": source,
               "project": os.path.abspath(args.output),
               "subtitle_ass": meta["ass_path"], "subtitle_srt_review": srt_review,
               "cues": len(cues), "duration": round(duration, 3), "warnings": warnings,
               "how_to_review": "Abra o .kdenlive: a legenda está na faixa de "
                                "legenda da timeline (editável na GUI; regrava o "
                                ".kdenlive.ass). O .srt ao lado é cópia de revisão.",
               "validation": validation}
    emit(payload, args.json,
         f"OK: {args.output} ({len(cues)} legendas, fonte {source})\n"
         f"  legenda editável: {meta['ass_path']}\n  revisão .srt: {srt_review}")
    return EXIT_OK if validation["valid"] else EXIT_INVALID


def cmd_cortes(args) -> int:
    err = _require_input(args)
    if err:
        return fail({"error": err}, args.json, EXIT_USAGE)
    info = probe_media(args.input)
    if not info["duration"]:
        return fail({"error": "não consegui sondar a duração (ffprobe ausente "
                              "ou mídia inválida)"}, args.json, EXIT_FAILED)
    warnings = []
    if not math.isfinite(args.threshold) or not 0.0 <= args.threshold <= 1.0:
        return fail({"error": "--threshold precisa estar entre 0 e 1"},
                    args.json, EXIT_USAGE)
    if not math.isfinite(args.min_scene) or args.min_scene < 0:
        return fail({"error": "--min-scene precisa ser >= 0"},
                    args.json, EXIT_USAGE)
    if args.cuts:
        try:
            cuts = sorted(float(c) for c in args.cuts.split(",") if c.strip())
        except ValueError:
            return fail({"error": f"--cuts inválido: {args.cuts!r} "
                                  "(use segundos separados por vírgula: 2.5,5.0)"},
                        args.json, EXIT_USAGE)
        if not all(math.isfinite(c) for c in cuts):
            return fail({"error": "--cuts não aceita nan/inf"},
                        args.json, EXIT_USAGE)
        ignored = [c for c in cuts if not 0 < c < info["duration"]]
        if ignored:
            warnings.append(f"cortes fora da mídia ignorados: {ignored}")
        source = "manual"
    else:
        try:
            cuts = detect_scene_cuts(args.input, args.threshold)
        except (RuntimeError, subprocess.SubprocessError) as exc:
            return fail({"error": str(exc)}, args.json, EXIT_FAILED)
        source = f"ffmpeg-scene(threshold={args.threshold})"
    scenes = cuts_to_scenes(cuts, info["duration"], args.min_scene)
    if len(scenes) == 1:
        warnings.append("nenhum corte de cena detectado: projeto com um clipe só "
                        "(baixe --threshold ou passe --cuts)")
    guides = [{"pos": s["start"], "comment": f"Cena {i + 1}"}
              for i, s in enumerate(scenes[1:], 1)]
    meta = build_project(args.input, args.output, scenes, None,
                         sequence_name=args.name or "Cortes por cena",
                         guides=guides)
    validation = validate_project(args.output)
    payload = {"status": "ok" if validation["valid"] else "invalid",
               "applet": "cortes", "source": source, "cuts": cuts,
               "scenes": scenes, "scene_count": len(scenes),
               "duration": round(info["duration"], 3),
               "project": os.path.abspath(args.output),
               "warnings": warnings, "validation": validation}
    emit(payload, args.json,
         f"OK: {args.output} ({len(scenes)} cenas, fonte {source})\n"
         + "\n".join(f"  cena {i + 1}: {s['start']:.2f}s–{s['end']:.2f}s"
                     for i, s in enumerate(scenes)))
    return EXIT_OK if validation["valid"] else EXIT_INVALID


def cmd_validar(args) -> int:
    validation = validate_project(args.project)
    payload = {"status": "ok" if validation["valid"] else "invalid",
               "validation": validation}
    human = ("VÁLIDO: " if validation["valid"] else "INVÁLIDO: ") + args.project
    if validation["errors"]:
        human += "\n" + "\n".join(f"  erro: {e}" for e in validation["errors"])
    if validation["warnings"]:
        human += "\n" + "\n".join(f"  aviso: {w}" for w in validation["warnings"])
    emit(payload, args.json, human)
    return EXIT_OK if validation["valid"] else EXIT_INVALID


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="type_b1.py",
        description="Applets tipo B da Fase 23: geram projeto .kdenlive editável "
                    "(legenda automática / cortes por cena). Sem interativo; "
                    "use --json para saída de máquina.",
        epilog="Exemplos:\n"
               "  python3 type_b1.py check --json\n"
               "  python3 type_b1.py legenda --input v.mp4 --srt v.srt --output p.kdenlive --json\n"
               "  python3 type_b1.py legenda --input v.mp4 --output p.kdenlive --language pt --json\n"
               "  python3 type_b1.py cortes --input v.mp4 --output p.kdenlive --threshold 0.4 --json\n"
               "  python3 type_b1.py cortes --input v.mp4 --output p.kdenlive --cuts 2.5,5.0 --json\n"
               "  python3 type_b1.py validar --project p.kdenlive --json\n"
               "Códigos de saída: 0 ok, 2 uso/entrada, 3 sem backend, "
               "4 backend/ffmpeg falhou, 5 validação falhou.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--version", action="version", version=f"type-b1 {VERSION}")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("check", help="mostra quais backends de transcrição existem")
    p.add_argument("--model-path", default="", help="ggml-*.bin do whisper.cpp")
    p.add_argument("--vosk-model", default="", help="pasta do modelo Vosk")
    p.add_argument("--json", action="store_true", help="saída JSON (um objeto)")
    p.set_defaults(func=cmd_check)

    p = sub.add_parser("legenda", help="projeto .kdenlive com legenda editável "
                                       "(backend instalado ou --srt)")
    p.add_argument("--input", required=True, help="vídeo/áudio de entrada")
    p.add_argument("--output", required=True, help="projeto .kdenlive de saída")
    p.add_argument("--srt", default="", help=".srt/.vtt de entrada (dispensa backend)")
    p.add_argument("--backend", default="auto",
                   choices=["auto", "openai-whisper", "faster-whisper",
                            "whisper.cpp", "vosk"],
                   help="backend de transcrição (padrão: auto)")
    p.add_argument("--model", default="base",
                   help="modelo Whisper: tiny/base/small/medium/large (padrão: base)")
    p.add_argument("--model-path", default="", help="ggml-*.bin (whisper.cpp)")
    p.add_argument("--vosk-model", default="", help="pasta do modelo (vosk)")
    p.add_argument("--language", default="", help="idioma, ex.: pt (vazio = detectar)")
    p.add_argument("--name", default="", help="nome da sequência")
    p.add_argument("--json", action="store_true", help="saída JSON (um objeto)")
    p.set_defaults(func=cmd_legenda)

    p = sub.add_parser("cortes", help="projeto .kdenlive com clipes cortados por cena")
    p.add_argument("--input", required=True, help="vídeo de entrada")
    p.add_argument("--output", required=True, help="projeto .kdenlive de saída")
    p.add_argument("--threshold", type=float, default=0.4,
                   help="sensibilidade de cena 0–1, menor = mais cortes (padrão: 0.4)")
    p.add_argument("--min-scene", type=float, default=0.5,
                   help="duração mínima de cena em segundos (padrão: 0.5)")
    p.add_argument("--cuts", default="",
                   help="cortes manuais em segundos, ex.: 2.5,5.0 (dispensa detecção)")
    p.add_argument("--name", default="", help="nome da sequência")
    p.add_argument("--json", action="store_true", help="saída JSON (um objeto)")
    p.set_defaults(func=cmd_cortes)

    p = sub.add_parser("validar", help="valida XML/estrutura de um .kdenlive")
    p.add_argument("--project", required=True, help="arquivo .kdenlive")
    p.add_argument("--json", action="store_true", help="saída JSON (um objeto)")
    p.set_defaults(func=cmd_validar)
    return parser


def main(argv=None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError, TypeError) as exc:
        return fail({"error": f"{type(exc).__name__}: {exc}"},
                    getattr(args, "json", False), EXIT_FAILED)


if __name__ == "__main__":
    sys.exit(main())
