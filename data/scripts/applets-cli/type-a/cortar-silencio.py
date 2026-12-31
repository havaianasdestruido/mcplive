#!/usr/bin/env python3
"""Corta os trechos de silêncio de um vídeo/áudio (sem IA, só ffmpeg).

Detecta silêncio com o filtro `silencedetect`, inverte os intervalos,
aplica um respiro (padding) em volta de cada trecho falado, funde
trechos que se encostam e remonta com trim+concat (re-encode).
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (MP4_AUDIO, MP4_VIDEO, AppletError, add_common_args,
                     check_input, check_output, default_output, duration_of,
                     emit, fmt_cmd, main_guard, probe, require_tools,
                     run_ffmpeg, stream_of, make_parser)


def detect_silences(inp: Path, threshold_db: float, min_silence: float,
                    duration: float) -> list[tuple[float, float]]:
    """Roda silencedetect e devolve [(início, fim)] dos silêncios."""
    require_tools("ffmpeg")
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-i", str(inp),
           "-af", f"silencedetect=noise={threshold_db}dB:d={min_silence}",
           "-f", "null", "-"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AppletError("silencedetect falhou:\n" +
                          "\n".join(r.stderr.strip().splitlines()[-8:]))
    silences: list[tuple[float, float]] = []
    start: float | None = None
    for line in r.stderr.splitlines():
        m = re.search(r"silence_start:\s*([\d.]+)", line)
        if m:
            start = float(m.group(1))
            continue
        m = re.search(r"silence_end:\s*([\d.]+)", line)
        if m and start is not None:
            silences.append((start, float(m.group(1))))
            start = None
    if start is not None:  # silêncio até o fim do arquivo
        silences.append((start, duration))
    return silences


def keep_segments(silences: list[tuple[float, float]], duration: float,
                  pad: float) -> list[tuple[float, float]]:
    """Inverte os silêncios, aplica o respiro e funde trechos encostados."""
    keep: list[tuple[float, float]] = []
    cursor = 0.0
    for s, e in silences:
        if s > cursor:
            keep.append((cursor, s))
        cursor = max(cursor, e)
    if cursor < duration:
        keep.append((cursor, duration))
    padded = [(max(0.0, s - pad), min(duration, e + pad)) for s, e in keep]
    merged: list[tuple[float, float]] = []
    for s, e in padded:
        if merged and s <= merged[-1][1] + 0.001:
            merged[-1] = (merged[-1][0], max(merged[-1][1], e))
        else:
            merged.append((s, e))
    return [(s, e) for s, e in merged if e - s > 0.01]


def build_cmd(inp: Path, out: Path, segments: list[tuple[float, float]],
              has_video: bool) -> list[str]:
    parts: list[str] = []
    labels = ""
    for i, (s, e) in enumerate(segments):
        if has_video:
            parts.append(f"[0:v]trim=start={s:.3f}:end={e:.3f},setpts=PTS-STARTPTS[v{i}]")
            labels += f"[v{i}]"
        parts.append(f"[0:a]atrim=start={s:.3f}:end={e:.3f},asetpts=PTS-STARTPTS[a{i}]")
        labels += f"[a{i}]"
    n = len(segments)
    if has_video:
        parts.append(f"{labels}concat=n={n}:v=1:a=1[vout][aout]")
        maps = ["-map", "[vout]", "-map", "[aout]"] + MP4_VIDEO + MP4_AUDIO
    else:
        parts.append(f"{labels}concat=n={n}:v=0:a=1[aout]")
        maps = ["-map", "[aout]"]
        if out.suffix.lower() in (".mp3",):
            maps += ["-c:a", "libmp3lame", "-b:a", "192k"]
        elif out.suffix.lower() in (".wav",):
            maps += ["-c:a", "pcm_s16le"]
        else:
            maps += MP4_AUDIO
    return (["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp),
             "-filter_complex", ";".join(parts)] + maps + [str(out)])


def main() -> None:
    p = make_parser(
        prog="cortar-silencio.py",
        description="Remove trechos de silêncio de vídeo/áudio (ffmpeg silencedetect).",
        epilog="Exemplos:\n"
               "  cortar-silencio.py entrevista.mp4\n"
               "  cortar-silencio.py aula.mp4 -o aula-curta.mp4 --limiar-db -35 "
               "--tolerancia 0.6 --respiro-ms 150\n"
               "  cortar-silencio.py podcast.mp3 --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="arquivo de vídeo ou áudio de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>-sem-silencio<ext>)")
    p.add_argument("--limiar-db", type=float, default=-40.0, metavar="DB",
                   help="limiar de silêncio em dB; abaixo disso é silêncio (padrão: -40)")
    p.add_argument("--tolerancia", type=float, default=0.5, metavar="SEG",
                   help="duração mínima (s) para um trecho contar como silêncio "
                        "cortável; pausas mais curtas são mantidas (padrão: 0.5)")
    p.add_argument("--respiro-ms", type=float, default=120.0, metavar="MS",
                   help="respiro mantido antes/depois de cada trecho falado, "
                        "em ms (padrão: 120)")
    add_common_args(p)
    args = p.parse_args()

    if args.tolerancia <= 0:
        raise AppletError("--tolerancia deve ser > 0")
    if args.respiro_ms < 0:
        raise AppletError("--respiro-ms deve ser >= 0")
    inp = check_input(args.entrada)
    info = probe(inp)
    if not stream_of(info, "audio"):
        raise AppletError("a entrada não tem stream de áudio; nada para detectar")
    has_video = stream_of(info, "video") is not None
    duration = duration_of(info)
    out = check_output(args.saida or default_output(inp, "-sem-silencio"),
                       args.overwrite, entrada=inp)

    silences = detect_silences(inp, args.limiar_db, args.tolerancia, duration)
    segments = keep_segments(silences, duration, args.respiro_ms / 1000.0)
    if not segments:
        raise AppletError("o arquivo inteiro está abaixo do limiar de silêncio; "
                          "tente um --limiar-db menor (ex.: -50)")
    kept = sum(e - s for s, e in segments)
    cmd = build_cmd(inp, out, segments, has_video)
    run_ffmpeg(cmd, dry_run=args.dry_run)

    result = {
        "ok": True, "applet": "cortar-silencio",
        "entrada": str(inp), "saida": str(out), "dry_run": args.dry_run,
        "limiar_db": args.limiar_db, "tolerancia_s": args.tolerancia,
        "respiro_ms": args.respiro_ms,
        "duracao_original_s": round(duration, 3),
        "duracao_final_s": round(kept, 3),
        "removido_s": round(duration - kept, 3),
        "silencios_detectados": len(silences),
        "trechos_mantidos": [{"inicio": round(s, 3), "fim": round(e, 3)}
                             for s, e in segments],
        "comando": fmt_cmd(cmd),
    }
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out}",
        f"duração: {duration:.2f}s -> {kept:.2f}s "
        f"({duration - kept:.2f}s de silêncio removidos, "
        f"{len(segments)} trecho(s) mantido(s))",
    ])


if __name__ == "__main__":
    main_guard(main)
