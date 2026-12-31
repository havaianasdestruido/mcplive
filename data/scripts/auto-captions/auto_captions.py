#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""auto-captions — legendas automáticas (Fase 18, script do editor).

Transcreve um arquivo de áudio/vídeo com Whisper (quando disponível) e
produz dois artefatos:

1. um ``.srt`` pronto para importar como faixa de legenda;
2. um ``plan.json`` com os segmentos normalizados (início/fim/texto/linhas),
   para o editor ou o MCP aplicarem a legenda sem reparsear o SRT.

Backends, nesta ordem (o primeiro utilizável vence):

1. ``openai-whisper`` (módulo Python ``whisper``) — o mesmo usado pelo
   script upstream ``data/scripts/whisper/whispertosrt.py``;
2. ``faster-whisper`` (módulo Python ``faster_whisper``);
3. ``whisper.cpp`` (binário ``whisper-cli`` no PATH + arquivo de modelo
   informado em ``--model-path``).

Fallback honesto: sem nenhum backend utilizável o script **não inventa
legenda**. Ele grava o plano com ``status="blocked"`` (motivo + como
instalar), não cria SRT e sai com código 3. Um SRT vazio só é criado se
``--allow-empty-srt`` for passado explicitamente, e o plano marca isso.

Uso (CLI)::

    python3 auto_captions.py --input clip.mp4 --output clip.srt \
        --plan clip.plan.json --model base --language pt

Uso (estilo editor, ``chave=valor``, como os scripts upstream)::

    python3 auto_captions.py input=clip.mp4 output=clip.srt model=base

Diagnóstico de backends: ``--check``. Sem transcrever: ``--dry-run``.

Somente biblioteca padrão no núcleo; Whisper é importado tardiamente.
Progresso é impresso como ``NN%| mensagem`` (convenção dos scripts
upstream do Kdenlive).
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import textwrap

SCRIPT_ID = "auto-captions"
SCRIPT_VERSION = "1.0.0"
PLAN_VERSION = 1

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_NO_BACKEND = 3
EXIT_BACKEND_FAILED = 4

INSTALL_HINT = (
    "Nenhum backend Whisper utilizável foi encontrado. Opções: "
    "(1) pip install openai-whisper  (usa os requirements em "
    "data/scripts/whisper/requirements-whisper.txt); "
    "(2) pip install faster-whisper; "
    "(3) instalar o whisper.cpp (binário whisper-cli) e passar "
    "--model-path /caminho/para/ggml-*.bin. "
    "Nenhuma legenda foi gerada."
)


def progress(pct: int, msg: str) -> None:
    print(f"{max(0, min(100, pct))}%| {msg}", flush=True)


# --------------------------------------------------------------------------
# Segmentos: normalização, divisão, quebra de linha, SRT (núcleo puro)
# --------------------------------------------------------------------------

_WS_RUN = re.compile(r"[^\S ]|\s\s|^\s|\s$")


def _clean_text(text: str) -> str:
    text = str(text or "")
    # Fast path: already single-spaced with no edge whitespace, so
    # split/join would rebuild the identical string (the common case
    # for recognizer output, called per segment and per word).
    if text and not _WS_RUN.search(text):
        return text
    return " ".join(text.split())


def wrap_lines(text: str, max_line_width: int, max_line_count: int) -> list[str]:
    if max_line_width <= 0 or len(text) <= max_line_width:
        # Fits on one line: textwrap would return [text] after a full
        # scan; most captions fit, so skip it.
        return [text]
    lines = textwrap.wrap(text, width=max_line_width, break_long_words=False,
                          break_on_hyphens=False) or [text]
    if max_line_count > 0 and len(lines) > max_line_count:
        # Não trunca texto: junta o excedente na última linha permitida.
        lines = lines[: max_line_count - 1] + [" ".join(lines[max_line_count - 1:])]
    return lines


def _split_segment(seg: dict, max_chars: int, max_duration: float) -> list[dict]:
    """Divide um segmento longo demais, usando timestamps de palavra se houver."""
    text = seg["text"]
    duration = seg["end"] - seg["start"]
    if len(text) <= max_chars and duration <= max_duration:
        return [seg]
    words = seg.get("words") or []
    # Clean each word once; the old code re-cleaned every word in the
    # filter, the loop and again in each chunk join.
    timed = [(w, _clean_text(w.get("word", ""))) for w in words]
    timed = [(w, t) for w, t in timed if t]
    chunks: list[dict] = []
    if timed:
        cur: list[tuple[dict, str]] = []
        cur_len = 0
        for w, wtext in timed:
            would = cur_len + (1 if cur else 0) + len(wtext)
            span = float(w["end"]) - float(cur[0][0]["start"]) if cur else 0.0
            if cur and (would > max_chars or span > max_duration):
                chunks.append({
                    "start": float(cur[0][0]["start"]),
                    "end": float(cur[-1][0]["end"]),
                    "text": " ".join(t for _, t in cur),
                    "split_method": "word-timestamps",
                })
                cur, cur_len = [], 0
            cur.append((w, wtext))
            cur_len += (1 if len(cur) > 1 else 0) + len(wtext)
        if cur:
            chunks.append({
                "start": float(cur[0][0]["start"]),
                "end": float(cur[-1][0]["end"]),
                "text": " ".join(t for _, t in cur),
                "split_method": "word-timestamps",
            })
        return chunks or [seg]
    # Sem timestamps de palavra: divide proporcionalmente aos caracteres.
    pieces = textwrap.wrap(text, width=max(10, max_chars),
                           break_long_words=False, break_on_hyphens=False) or [text]
    total = sum(len(p) for p in pieces) or 1
    cursor = seg["start"]
    for i, piece in enumerate(pieces):
        if i == len(pieces) - 1:
            end = seg["end"]
        else:
            end = cursor + duration * (len(piece) / total)
        chunks.append({"start": cursor, "end": end, "text": piece,
                       "split_method": "proportional"})
        cursor = end
    return chunks


def normalize_segments(raw: list[dict], *, offset: float = 0.0,
                       min_duration: float = 0.8, max_duration: float = 7.0,
                       max_line_width: int = 42,
                       max_line_count: int = 2) -> tuple[list[dict], list[str]]:
    warnings: list[str] = []
    max_chars = max_line_width * max(1, max_line_count) if max_line_width > 0 else 10**9
    segs: list[dict] = []
    for item in raw or []:
        text = _clean_text(item.get("text", ""))
        if not text:
            continue
        try:
            start = float(item["start"]) + offset
            end = float(item["end"]) + offset
        except (KeyError, TypeError, ValueError):
            warnings.append(f"segmento sem timestamps válidos ignorado: {text[:40]!r}")
            continue
        if start < 0:
            start = 0.0
        if end <= start:
            end = start + min_duration
        seg = {"start": start, "end": end, "text": text}
        if item.get("words"):
            seg["words"] = [
                {"word": w.get("word", ""),
                 "start": float(w["start"]) + offset,
                 "end": float(w["end"]) + offset}
                for w in item["words"]
                if isinstance(w, dict) and "start" in w and "end" in w
            ]
        segs.extend(_split_segment(seg, max_chars, max_duration))
    segs.sort(key=lambda s: (s["start"], s["end"]))
    out: list[dict] = []
    for seg in segs:
        if out and seg["start"] < out[-1]["end"]:
            # Sobreposição: encurta o anterior, sem apagar texto.
            out[-1]["end"] = max(out[-1]["start"] + 0.1, seg["start"])
        if seg["end"] - seg["start"] < min_duration:
            seg["end"] = seg["start"] + min_duration
        seg.pop("words", None)  # owned dict; no copy needed to strip
        seg["start"] = round(seg["start"], 3)
        seg["end"] = round(seg["end"], 3)
        seg["lines"] = wrap_lines(seg["text"], max_line_width, max_line_count)
        out.append(seg)
    for i, seg in enumerate(out, 1):
        seg["index"] = i
    return out, warnings


def format_timestamp(seconds: float) -> str:
    ms = int(round(max(0.0, seconds) * 1000))
    h, ms = divmod(ms, 3_600_000)
    m, ms = divmod(ms, 60_000)
    s, ms = divmod(ms, 1000)
    return f"{h:02d}:{m:02d}:{s:02d},{ms:03d}"


def render_srt(segments: list[dict]) -> str:
    blocks = []
    for seg in segments:
        blocks.append(
            f"{seg['index']}\n"
            f"{format_timestamp(seg['start'])} --> {format_timestamp(seg['end'])}\n"
            + "\n".join(seg["lines"])
        )
    return "\n\n".join(blocks) + ("\n" if blocks else "")


# --------------------------------------------------------------------------
# Backends
# --------------------------------------------------------------------------

def detect_backends(model_path: str = "") -> list[dict]:
    found = []
    for name, module in (("openai-whisper", "whisper"),
                         ("faster-whisper", "faster_whisper")):
        try:
            available = (module in sys.modules
                         or importlib.util.find_spec(module) is not None)
        except (ImportError, ValueError):
            available = False
        found.append({"backend": name, "kind": "python-module",
                      "available": available,
                      "detail": f"módulo {module} " + ("presente" if available
                                                        else "não instalado")})
    cli = shutil.which("whisper-cli") or shutil.which("whisper-cpp")
    model_ok = bool(model_path) and os.path.isfile(model_path)
    found.append({
        "backend": "whisper.cpp", "kind": "cli",
        "available": bool(cli) and model_ok,
        "detail": (f"binário {cli}" if cli else "whisper-cli não está no PATH")
                  + ("; modelo ok" if model_ok
                     else "; falta --model-path válido"),
    })
    return found


def transcribe_openai_whisper(path: str, opts: argparse.Namespace) -> tuple[list[dict], str]:
    import whisper  # import tardio: só quando o backend existe

    progress(10, f"carregando modelo {opts.model} (openai-whisper)")
    model = whisper.load_model(opts.model, device=opts.device or None)
    progress(30, "transcrevendo")
    result = model.transcribe(
        path,
        language=opts.language or None,
        task=opts.task,
        fp16=(opts.device == "cuda"),
        word_timestamps=opts.word_timestamps,
        initial_prompt=opts.initial_prompt or None,
        verbose=False,
    )
    return list(result.get("segments") or []), str(result.get("language") or "")


def transcribe_faster_whisper(path: str, opts: argparse.Namespace) -> tuple[list[dict], str]:
    from faster_whisper import WhisperModel  # import tardio

    progress(10, f"carregando modelo {opts.model} (faster-whisper)")
    model = WhisperModel(opts.model, device=opts.device or "auto")
    progress(30, "transcrevendo")
    segments, info = model.transcribe(
        path,
        language=opts.language or None,
        task=opts.task,
        word_timestamps=opts.word_timestamps,
        initial_prompt=opts.initial_prompt or None,
    )
    raw = []
    for seg in segments:
        item = {"start": seg.start, "end": seg.end, "text": seg.text}
        if getattr(seg, "words", None):
            item["words"] = [{"word": w.word, "start": w.start, "end": w.end}
                             for w in seg.words]
        raw.append(item)
    return raw, str(getattr(info, "language", "") or "")


def transcribe_whisper_cpp(path: str, opts: argparse.Namespace) -> tuple[list[dict], str]:
    cli = shutil.which("whisper-cli") or shutil.which("whisper-cpp")
    with tempfile.TemporaryDirectory(prefix="auto-captions-") as tmp:
        wav = path
        if not path.lower().endswith(".wav"):
            ffmpeg = opts.ffmpeg or shutil.which("ffmpeg")
            if not ffmpeg:
                raise RuntimeError(
                    "whisper.cpp precisa de WAV 16 kHz e o ffmpeg não foi "
                    "encontrado para converter a entrada")
            wav = os.path.join(tmp, "audio.wav")
            progress(15, "extraindo áudio (ffmpeg, 16 kHz mono)")
            subprocess.run([ffmpeg, "-y", "-i", path, "-ar", "16000",
                            "-ac", "1", wav],
                           check=True, capture_output=True, text=True,
                           timeout=3600)
        out_base = os.path.join(tmp, "out")
        cmd = [cli, "-m", opts.model_path, "-f", wav, "-oj", "-of", out_base]
        if opts.language:
            cmd += ["-l", opts.language]
        if opts.task == "translate":
            cmd.append("-tr")
        progress(30, "transcrevendo (whisper.cpp)")
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=3600)
        if proc.returncode != 0:
            raise RuntimeError(f"whisper-cli falhou ({proc.returncode}): "
                               f"{proc.stderr.strip()[-500:]}")
        with open(out_base + ".json", encoding="utf-8") as fh:
            data = json.load(fh)
    raw = []
    for item in data.get("transcription") or []:
        offsets = item.get("offsets") or {}
        raw.append({"start": (offsets.get("from") or 0) / 1000.0,
                    "end": (offsets.get("to") or 0) / 1000.0,
                    "text": item.get("text", "")})
    language = str((data.get("result") or {}).get("language") or "")
    return raw, language


BACKEND_RUNNERS = {
    "openai-whisper": transcribe_openai_whisper,
    "faster-whisper": transcribe_faster_whisper,
    "whisper.cpp": transcribe_whisper_cpp,
}


# --------------------------------------------------------------------------
# Plano / CLI
# --------------------------------------------------------------------------

def build_plan(opts: argparse.Namespace, *, status: str, backend: str = "",
               language: str = "", segments: list[dict] | None = None,
               warnings: list[str] | None = None, reason: str = "",
               backends: list[dict] | None = None) -> dict:
    segments = segments or []
    plan = {
        "plan_version": PLAN_VERSION,
        "script": SCRIPT_ID,
        "script_version": SCRIPT_VERSION,
        "status": status,  # ok | blocked | dry_run | error
        "input": os.path.abspath(opts.input) if opts.input else "",
        "output_srt": os.path.abspath(opts.output) if opts.output else "",
        "backend": backend or None,
        "model": opts.model,
        "language_requested": opts.language or None,
        "language_detected": language or None,
        "task": opts.task,
        "parameters": {
            "device": opts.device,
            "max_line_width": opts.max_line_width,
            "max_line_count": opts.max_line_count,
            "min_duration": opts.min_duration,
            "max_duration": opts.max_duration,
            "offset": opts.offset,
            "word_timestamps": opts.word_timestamps,
        },
        "segment_count": len(segments),
        "duration_seconds": segments[-1]["end"] if segments else 0.0,
        "segments": segments,
        "warnings": warnings or [],
    }
    if reason:
        plan["reason"] = reason
    if backends is not None:
        plan["backends_checked"] = backends
    return plan


def write_json(path: str, data: dict) -> None:
    parent = os.path.dirname(os.path.abspath(path))
    os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8") as fh:
        # Machine-read plan: pretty-printing 20k segments cost ~4x the
        # dump time and ~30% more bytes for no reader benefit.
        json.dump(data, fh, ensure_ascii=False, separators=(",", ":"), allow_nan=False)
        fh.write("\n")


def parse_args(argv: list[str]) -> argparse.Namespace:
    # Estilo editor: tudo chave=valor (como whispertosrt.py upstream).
    if argv and all("=" in a and not a.startswith("-") for a in argv):
        argv = [f"--{k.replace('_', '-')}={v}"
                for k, v in (a.split("=", 1) for a in argv)]
    p = argparse.ArgumentParser(
        prog="auto_captions.py",
        description="Legendas automáticas com Whisper -> SRT + plano JSON.")
    p.add_argument("--input", default="", help="arquivo de áudio/vídeo de entrada")
    p.add_argument("--output", default="",
                   help="SRT de saída (padrão: entrada com .srt)")
    p.add_argument("--plan", default="",
                   help="plano JSON de saída (padrão: saída com .plan.json)")
    p.add_argument("--model", default="base",
                   help="modelo Whisper: tiny|base|small|medium|large|... (padrão: base)")
    p.add_argument("--model-path", default="",
                   help="arquivo ggml-*.bin (obrigatório p/ whisper.cpp)")
    p.add_argument("--language", default="",
                   help="idioma (ex.: pt, en); vazio = detectar")
    p.add_argument("--task", choices=("transcribe", "translate"),
                   default="transcribe")
    p.add_argument("--device", default="cpu", help="cpu|cuda|auto (padrão: cpu)")
    p.add_argument("--max-line-width", type=int, default=42)
    p.add_argument("--max-line-count", type=int, default=2)
    p.add_argument("--min-duration", type=float, default=0.8,
                   help="duração mínima de cada legenda, em segundos")
    p.add_argument("--max-duration", type=float, default=7.0,
                   help="duração máxima antes de dividir o segmento")
    p.add_argument("--offset", type=float, default=0.0,
                   help="deslocamento aplicado a todos os timestamps (s)")
    p.add_argument("--word-timestamps", action="store_true",
                   help="pedir timestamps por palavra (divisão mais precisa)")
    p.add_argument("--initial-prompt", default="",
                   help="prompt inicial do Whisper (nomes próprios etc.)")
    p.add_argument("--ffmpeg", default="", help="caminho do ffmpeg (whisper.cpp)")
    p.add_argument("--backend", default="auto",
                   choices=("auto", "openai-whisper", "faster-whisper",
                            "whisper.cpp"),
                   help="forçar um backend específico")
    p.add_argument("--check", action="store_true",
                   help="só reportar quais backends estão disponíveis (JSON)")
    p.add_argument("--dry-run", action="store_true",
                   help="validar entrada/backend e gravar o plano, sem transcrever")
    p.add_argument("--allow-empty-srt", action="store_true",
                   help="sem backend, criar SRT vazio mesmo assim (marcado no plano)")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    opts = parse_args(list(sys.argv[1:] if argv is None else argv))
    backends = detect_backends(opts.model_path)

    if opts.check:
        print(json.dumps({"script": SCRIPT_ID, "version": SCRIPT_VERSION,
                          "any_available": any(b["available"] for b in backends),
                          "backends": backends},
                         ensure_ascii=False, indent=2))
        return EXIT_OK

    # Validate parameters before the backend check: an invalid value must
    # be a usage error (2), not masked as "no backend" (3), and NaN must
    # never reach the plan JSON (invalid for strict parsers).
    param_error = None
    if not 10 <= opts.max_line_width <= 120:
        param_error = "--max-line-width deve estar em [10, 120]"
    elif not 1 <= opts.max_line_count <= 4:
        param_error = "--max-line-count deve estar em [1, 4]"
    elif not math.isfinite(opts.min_duration) or opts.min_duration <= 0:
        param_error = "--min-duration deve ser finito e > 0"
    elif not math.isfinite(opts.max_duration) \
            or opts.max_duration < opts.min_duration:
        param_error = "--max-duration deve ser finito e >= --min-duration"
    elif not math.isfinite(opts.offset):
        param_error = "--offset deve ser um número finito"
    if param_error:
        print(f"erro: {param_error}", file=sys.stderr)
        return EXIT_USAGE
    if not opts.input:
        print("erro: --input é obrigatório", file=sys.stderr)
        return EXIT_USAGE
    if not os.path.isfile(opts.input):
        print(f"erro: entrada não encontrada: {opts.input}", file=sys.stderr)
        return EXIT_USAGE
    if not opts.output:
        opts.output = os.path.splitext(opts.input)[0] + ".srt"
    if not opts.plan:
        opts.plan = os.path.splitext(opts.output)[0] + ".plan.json"

    usable = [b for b in backends if b["available"]
              and (opts.backend == "auto" or b["backend"] == opts.backend)]

    if opts.dry_run:
        status = "dry_run" if usable else "blocked"
        plan = build_plan(opts, status=status,
                          backend=usable[0]["backend"] if usable else "",
                          reason="" if usable else INSTALL_HINT,
                          backends=backends)
        write_json(opts.plan, plan)
        progress(100, f"dry-run: plano em {opts.plan} (status={status})")
        return EXIT_OK if usable else EXIT_NO_BACKEND

    if not usable:
        # Fallback honesto: plano bloqueado, nenhum SRT inventado.
        plan = build_plan(opts, status="blocked", reason=INSTALL_HINT,
                          backends=backends)
        if opts.allow_empty_srt:
            parent = os.path.dirname(os.path.abspath(opts.output))
            os.makedirs(parent, exist_ok=True)
            with open(opts.output, "w", encoding="utf-8") as fh:
                fh.write("")
            plan["empty_srt_created"] = True
            plan["warnings"].append(
                "SRT vazio criado apenas porque --allow-empty-srt foi "
                "passado; ele NÃO contém transcrição.")
        write_json(opts.plan, plan)
        print(f"erro: {INSTALL_HINT}", file=sys.stderr)
        print(f"plano (bloqueado) gravado em {opts.plan}", file=sys.stderr)
        return EXIT_NO_BACKEND

    backend = usable[0]["backend"]
    progress(5, f"backend: {backend}")
    try:
        raw, language = BACKEND_RUNNERS[backend](opts.input, opts)
    except Exception as exc:  # backend existe mas falhou: reportar, não fingir
        plan = build_plan(opts, status="error", backend=backend,
                          reason=f"{type(exc).__name__}: {exc}",
                          backends=backends)
        write_json(opts.plan, plan)
        print(f"erro no backend {backend}: {exc}", file=sys.stderr)
        return EXIT_BACKEND_FAILED

    progress(85, "normalizando segmentos")
    segments, warnings = normalize_segments(
        raw, offset=opts.offset, min_duration=opts.min_duration,
        max_duration=opts.max_duration, max_line_width=opts.max_line_width,
        max_line_count=opts.max_line_count)
    if not segments:
        warnings.append("o backend não retornou nenhum segmento com texto "
                        "(áudio sem fala?) — SRT vazio, sem legenda inventada")
    parent = os.path.dirname(os.path.abspath(opts.output))
    os.makedirs(parent, exist_ok=True)
    with open(opts.output, "w", encoding="utf-8") as fh:
        fh.write(render_srt(segments))
    plan = build_plan(opts, status="ok", backend=backend, language=language,
                      segments=segments, warnings=warnings)
    write_json(opts.plan, plan)
    progress(100, f"{len(segments)} legendas -> {opts.output} (+ {opts.plan})")
    return EXIT_OK


if __name__ == "__main__":
    sys.exit(main())
