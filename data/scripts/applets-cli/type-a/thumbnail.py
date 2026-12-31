#!/usr/bin/env python3
"""Gera thumbnail (capa) de um vídeo (sem IA, só ffmpeg).

Modos de escolha do frame:
  --tempo 12.5 / --tempo 00:00:12   frame num instante exato
  --porcentagem 25                  frame a 25% da duração
  --melhor                          frame mais representativo do miolo do
                                    vídeo (filtro `thumbnail` do ffmpeg,
                                    descarta o começo/fim)
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (AppletError, add_common_args, check_input, check_output,
                     duration_of, emit, fmt_cmd, main_guard, probe,
                     run_ffmpeg, stream_of, make_parser)

FORMATOS = {"jpg": ".jpg", "png": ".png", "webp": ".webp"}


def parse_tempo(t: str) -> float:
    try:
        if ":" in t:
            parts = [float(x) for x in t.split(":")]
            if len(parts) == 2:
                return parts[0] * 60 + parts[1]
            if len(parts) == 3:
                return parts[0] * 3600 + parts[1] * 60 + parts[2]
            raise ValueError
        return float(t)
    except ValueError:
        raise AppletError(f"tempo inválido: {t!r} (use segundos ou HH:MM:SS)")


def main() -> None:
    p = make_parser(
        prog="thumbnail.py",
        description="Extrai um frame do vídeo como thumbnail/capa.",
        epilog="Exemplos:\n"
               "  thumbnail.py video.mp4                        # melhor frame, JPG\n"
               "  thumbnail.py video.mp4 --tempo 00:00:12 --largura 1280\n"
               "  thumbnail.py video.mp4 --porcentagem 10 --formato png --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>-thumb.<formato>)")
    grupo = p.add_mutually_exclusive_group()
    grupo.add_argument("--tempo", metavar="TEMPO",
                       help="instante do frame (segundos ou HH:MM:SS)")
    grupo.add_argument("--porcentagem", type=float, metavar="0..100",
                       help="posição do frame em %% da duração")
    grupo.add_argument("--melhor", action="store_true",
                       help="frame mais representativo (padrão se nada for dado)")
    p.add_argument("--formato", choices=sorted(FORMATOS), default="jpg",
                   help="formato da imagem (padrão: jpg)")
    p.add_argument("--largura", type=int, metavar="PX",
                   help="redimensiona para esta largura mantendo a proporção")
    p.add_argument("--qualidade", type=int, default=2, metavar="2..31",
                   help="qualidade JPG/WebP (menor = melhor; padrão: 2)")
    add_common_args(p)
    args = p.parse_args()

    inp = check_input(args.entrada)
    info = probe(inp)
    video = stream_of(info, "video")
    if not video:
        raise AppletError("a entrada não tem stream de vídeo")
    duration = duration_of(info)
    out = check_output(
        args.saida or inp.with_name(f"{inp.stem}-thumb{FORMATOS[args.formato]}"),
        args.overwrite, entrada=inp)

    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y"]
    filtros: list[str] = []
    if args.tempo is not None or args.porcentagem is not None:
        if args.tempo is not None:
            t = parse_tempo(args.tempo)
            modo = "tempo"
        else:
            if not 0 <= args.porcentagem <= 100:
                raise AppletError("--porcentagem deve estar entre 0 e 100")
            t = duration * args.porcentagem / 100.0
            modo = "porcentagem"
        if t >= duration:
            raise AppletError(f"tempo {t:.2f}s além da duração ({duration:.2f}s)")
        # -ss antes do -i = busca rápida; frame exato o bastante p/ capa.
        cmd += ["-ss", f"{t:.3f}", "-i", str(inp), "-frames:v", "1"]
        instante = round(t, 3)
    else:
        modo, instante = "melhor", None
        # Amostra o miolo (10%..90%) e deixa o filtro thumbnail escolher.
        inicio, trecho = duration * 0.10, max(duration * 0.80, 0.1)
        cmd += ["-ss", f"{inicio:.3f}", "-t", f"{trecho:.3f}",
                "-i", str(inp), "-frames:v", "1"]
        filtros.append("thumbnail=n=300")
    if args.largura:
        if args.largura < 16:
            raise AppletError("--largura deve ser >= 16")
        filtros.append(f"scale={args.largura}:-2:flags=lanczos")
    if filtros:
        cmd += ["-vf", ",".join(filtros)]
    if args.formato == "jpg":
        cmd += ["-q:v", str(args.qualidade)]
    elif args.formato == "webp":
        cmd += ["-c:v", "libwebp", "-q:v", str(max(0, 100 - args.qualidade * 3))]
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)
    if not args.dry_run and (not out.is_file() or out.stat().st_size == 0):
        raise AppletError("ffmpeg não gerou a thumbnail (frame fora do vídeo?)")

    result = {"ok": True, "applet": "thumbnail", "entrada": str(inp),
              "saida": str(out), "dry_run": args.dry_run, "modo": modo,
              "instante_s": instante, "duracao_s": round(duration, 3),
              "formato": args.formato,
              "tamanho_bytes": out.stat().st_size if out.is_file() else None,
              "comando": fmt_cmd(cmd)}
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out} "
        f"(modo {modo}" + (f", t={instante}s" if instante is not None else "") + ")",
    ])


if __name__ == "__main__":
    main_guard(main)
