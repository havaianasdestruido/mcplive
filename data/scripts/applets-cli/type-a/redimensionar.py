#!/usr/bin/env python3
"""Redimensiona vídeo (sem IA, só ffmpeg scale/crop/pad).

Formas de pedir o tamanho:
  --preset 720p | 1080p | 480p | 360p | 4k | vertical-1080x1920 ...
  --largura 1280            (altura automática, proporção mantida)
  --altura 720              (largura automática)
  --tamanho 1280x720        (exato; combine com --modo)
Modos quando a proporção muda: manter (encaixa, pode mudar a proporção
final), preencher (crop central), barras (pad preto), esticar.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (MP4_AUDIO, MP4_VIDEO, AppletError, add_common_args,
                     check_input, check_output, default_output, emit, fmt_cmd,
                     main_guard, probe, run_ffmpeg, stream_of, make_parser)

PRESETS = {
    "4k": (3840, 2160), "1440p": (2560, 1440), "1080p": (1920, 1080),
    "720p": (1280, 720), "480p": (854, 480), "360p": (640, 360),
    "vertical-1080x1920": (1080, 1920), "vertical-720x1280": (720, 1280),
    "quadrado-1080": (1080, 1080),
}


def parse_tamanho(t: str) -> tuple[int, int]:
    m = re.fullmatch(r"(\d+)[xX](\d+)", t.strip())
    if not m:
        raise AppletError(f"tamanho inválido: {t!r} (use LARGURAxALTURA, ex.: 1280x720)")
    return int(m.group(1)), int(m.group(2))


def filtro(w: int | None, h: int | None, modo: str, cor_barra: str) -> str:
    if w and not h:
        return f"scale={w}:-2:flags=lanczos"
    if h and not w:
        return f"scale=-2:{h}:flags=lanczos"
    assert w and h
    if modo == "esticar":
        return f"scale={w}:{h}:flags=lanczos,setsar=1"
    if modo == "manter":  # encaixa dentro da caixa, sem barras
        return (f"scale={w}:{h}:force_original_aspect_ratio=decrease:"
                f"flags=lanczos,scale=trunc(iw/2)*2:trunc(ih/2)*2,setsar=1")
    if modo == "preencher":  # cobre a caixa e corta o excesso no centro
        return (f"scale={w}:{h}:force_original_aspect_ratio=increase:"
                f"flags=lanczos,crop={w}:{h},setsar=1")
    # barras: encaixa e completa com pad
    return (f"scale={w}:{h}:force_original_aspect_ratio=decrease:flags=lanczos,"
            f"pad={w}:{h}:(ow-iw)/2:(oh-ih)/2:color={cor_barra},setsar=1")


def main() -> None:
    p = make_parser(
        prog="redimensionar.py",
        description="Redimensiona vídeo por preset, largura, altura ou tamanho exato.",
        epilog="Exemplos:\n"
               "  redimensionar.py video.mp4 --preset 720p\n"
               "  redimensionar.py video.mp4 --largura 854\n"
               "  redimensionar.py video.mp4 --preset vertical-1080x1920 "
               "--modo preencher\n"
               "  redimensionar.py video.mp4 --tamanho 1080x1080 --modo barras --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>-<largura>x<altura><ext>)")
    grupo = p.add_mutually_exclusive_group(required=True)
    grupo.add_argument("--preset", choices=sorted(PRESETS),
                       help="tamanho pronto: " + ", ".join(
                           f"{k}={v[0]}x{v[1]}" for k, v in PRESETS.items()))
    grupo.add_argument("--largura", type=int, metavar="PX",
                       help="nova largura; altura segue a proporção")
    grupo.add_argument("--altura", type=int, metavar="PX",
                       help="nova altura; largura segue a proporção")
    grupo.add_argument("--tamanho", metavar="LxA",
                       help="tamanho exato, ex.: 1280x720")
    p.add_argument("--modo", choices=["manter", "preencher", "barras", "esticar"],
                   default="manter",
                   help="como lidar com mudança de proporção (só p/ preset/"
                        "tamanho): manter=encaixa sem barras, preencher=crop "
                        "central, barras=pad, esticar=distorce (padrão: manter)")
    p.add_argument("--cor-barra", default="black", metavar="COR",
                   help="cor das barras no modo barras (padrão: black)")
    p.add_argument("--fps", type=float, metavar="FPS",
                   help="também muda o fps de saída")
    p.add_argument("--sem-audio", action="store_true",
                   help="descarta o áudio")
    add_common_args(p)
    args = p.parse_args()

    if args.preset:
        w, h = PRESETS[args.preset]
    elif args.tamanho:
        w, h = parse_tamanho(args.tamanho)
    else:
        w, h = args.largura, args.altura
    for nome, v in (("largura", w), ("altura", h)):
        if v is not None and v < 16:
            raise AppletError(f"{nome} deve ser >= 16")
    inp = check_input(args.entrada)
    info = probe(inp)
    video = stream_of(info, "video")
    if not video:
        raise AppletError("a entrada não tem stream de vídeo")
    has_audio = stream_of(info, "audio") is not None and not args.sem_audio
    rotulo = f"{w or 'auto'}x{h or 'auto'}"
    out = check_output(args.saida or default_output(inp, f"-{rotulo}"),
                       args.overwrite, entrada=inp)

    vf = filtro(w, h, args.modo, args.cor_barra)
    if args.fps:
        vf += f",fps={args.fps:g}"
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp),
           "-vf", vf] + MP4_VIDEO
    cmd += MP4_AUDIO if has_audio else ["-an"]
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)

    final = None
    if not args.dry_run:
        v2 = stream_of(probe(out), "video")
        if v2:
            final = {"largura": v2.get("width"), "altura": v2.get("height")}
    result = {"ok": True, "applet": "redimensionar", "entrada": str(inp),
              "saida": str(out), "dry_run": args.dry_run, "modo": args.modo,
              "origem": {"largura": video.get("width"),
                         "altura": video.get("height")},
              "pedido": {"largura": w, "altura": h}, "final": final,
              "comando": fmt_cmd(cmd)}
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out}",
        f"{video.get('width')}x{video.get('height')} -> "
        + (f"{final['largura']}x{final['altura']}" if final else rotulo)
        + f" (modo {args.modo})",
    ])


if __name__ == "__main__":
    main_guard(main)
