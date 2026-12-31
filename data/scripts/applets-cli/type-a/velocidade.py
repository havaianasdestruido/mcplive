#!/usr/bin/env python3
"""Muda a velocidade de vídeo/áudio (sem IA, só ffmpeg).

Vídeo: setpts. Áudio: atempo em cadeia (cada atempo aceita 0.5..100,
mas acima de ~2 degrada; encadeamos fatores <= 2), mantendo o tom
(pitch) por padrão. Com --tom-junto, o tom acompanha a velocidade
(efeito esquilo/câmera lenta clássico, via asetrate+aresample).
"""
from __future__ import annotations

import argparse
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (MP4_AUDIO, MP4_VIDEO, AppletError, add_common_args,
                     check_input, check_output, default_output, duration_of,
                     emit, fmt_cmd, main_guard, probe, run_ffmpeg, stream_of, make_parser)


def atempo_chain(fator: float) -> str:
    """Quebra o fator em atempos de no máximo 2x (e no mínimo 0.5x)."""
    partes: list[float] = []
    resto = fator
    while resto > 2.0:
        partes.append(2.0)
        resto /= 2.0
    while resto < 0.5:
        partes.append(0.5)
        resto /= 0.5
    partes.append(resto)
    return ",".join(f"atempo={p:.6f}" for p in partes)


def main() -> None:
    p = make_parser(
        prog="velocidade.py",
        description="Acelera ou desacelera vídeo/áudio mantendo o tom da voz.",
        epilog="Exemplos:\n"
               "  velocidade.py aula.mp4 --fator 1.5        # 1.5x mais rápido\n"
               "  velocidade.py replay.mp4 --fator 0.25     # câmera lenta\n"
               "  velocidade.py voz.mp3 --fator 2 --tom-junto --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo ou áudio de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>-<fator>x<ext>)")
    p.add_argument("--fator", type=float, required=True, metavar="X",
                   help="fator de velocidade: 2 = dobro, 0.5 = metade "
                        "(aceita 0.1..8)")
    p.add_argument("--tom-junto", action="store_true",
                   help="o tom (pitch) acompanha a velocidade em vez de "
                        "ser preservado")
    p.add_argument("--fps", type=float, metavar="FPS",
                   help="fps de saída do vídeo (padrão: o original; útil "
                        "p/ câmera lenta suave se a fonte tiver fps alto)")
    add_common_args(p)
    args = p.parse_args()

    if not 0.1 <= args.fator <= 8.0:
        raise AppletError("--fator deve estar entre 0.1 e 8")
    if math.isclose(args.fator, 1.0):
        raise AppletError("--fator 1 não muda nada; escolha outro valor")
    inp = check_input(args.entrada)
    info = probe(inp)
    video, audio = stream_of(info, "video"), stream_of(info, "audio")
    if not video and not audio:
        raise AppletError("a entrada não tem stream de vídeo nem de áudio")
    duration = duration_of(info)
    rotulo = f"{args.fator:g}".replace(".", "_")
    out = check_output(args.saida or default_output(inp, f"-{rotulo}x"),
                       args.overwrite, entrada=inp)

    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp)]
    if video:
        vf = f"setpts=PTS/{args.fator}"
        if args.fps:
            vf += f",fps={args.fps:g}"
        cmd += ["-vf", vf] + MP4_VIDEO
    if audio:
        if args.tom_junto:
            sr = int(audio.get("sample_rate") or 48000)
            af = f"asetrate={sr}*{args.fator},aresample={sr}"
        else:
            af = atempo_chain(args.fator)
        cmd += ["-af", af]
        ext = out.suffix.lower()
        if ext == ".mp3":
            cmd += ["-c:a", "libmp3lame", "-b:a", "192k"]
        elif ext == ".wav":
            cmd += ["-c:a", "pcm_s16le"]
        else:
            cmd += MP4_AUDIO
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)

    result = {"ok": True, "applet": "velocidade", "entrada": str(inp),
              "saida": str(out), "dry_run": args.dry_run,
              "fator": args.fator, "tom_preservado": not args.tom_junto,
              "duracao_original_s": round(duration, 3),
              "duracao_final_s": round(duration / args.fator, 3),
              "comando": fmt_cmd(cmd)}
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out}",
        f"velocidade {args.fator:g}x: {duration:.2f}s -> "
        f"{duration / args.fator:.2f}s",
    ])


if __name__ == "__main__":
    main_guard(main)
