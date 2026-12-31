#!/usr/bin/env python3
"""Chroma key com export transparente (sem IA, só ffmpeg).

Remove a cor de fundo (verde por padrão) com o filtro `chromakey` e
exporta com canal alfa de verdade:
  - WebM VP9  (yuva420p, leve, web/OBS)
  - MOV ProRes 4444 (yuva444p12le, edição profissional)
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (AppletError, add_common_args, check_input, check_output,
                     emit, fmt_cmd, main_guard, probe, run_ffmpeg, stream_of, make_parser)

FORMATOS = {
    "webm": (".webm", ["-c:v", "libvpx-vp9", "-pix_fmt", "yuva420p",
                       "-b:v", "0", "-crf", "18", "-row-mt", "1",
                       "-auto-alt-ref", "0"]),
    "mov": (".mov", ["-c:v", "prores_ks", "-profile:v", "4444",
                     "-pix_fmt", "yuva444p12le", "-alpha_bits", "16"]),
}


def normalize_color(cor: str) -> str:
    """Aceita 0x00FF00, #00FF00, 00FF00 ou nome CSS simples (green/blue...)."""
    c = cor.strip()
    if re.fullmatch(r"#?[0-9a-fA-F]{6}", c):
        return "0x" + c.lstrip("#").upper()
    if re.fullmatch(r"0x[0-9a-fA-F]{6}", c):
        return c
    if re.fullmatch(r"[a-zA-Z]+", c):
        return c.lower()
    raise AppletError(f"cor inválida: {cor!r} (use 0x00FF00, #00FF00 ou 'green')")


def main() -> None:
    p = make_parser(
        prog="chroma-key.py",
        description="Remove fundo colorido (chroma key) e exporta com transparência.",
        epilog="Exemplos:\n"
               "  chroma-key.py apresentador.mp4                      # WebM VP9 alpha\n"
               "  chroma-key.py apresentador.mp4 --formato mov        # ProRes 4444\n"
               "  chroma-key.py tela-azul.mp4 --formato ambos --cor 0x0000FF\n"
               "  chroma-key.py v.mp4 --similaridade 0.12 --suavidade 0.05 --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo com fundo de cor sólida")
    p.add_argument("-o", "--saida",
                   help="saída (só com um formato; padrão: <nome>-transparente.<ext>)")
    p.add_argument("--formato", choices=["webm", "mov", "ambos"], default="webm",
                   help="webm = VP9 com alfa; mov = ProRes 4444; ambos = os dois "
                        "(padrão: webm)")
    p.add_argument("--cor", default="0x00FF00", metavar="COR",
                   help="cor do fundo: 0x00FF00, #00FF00 ou nome (green/blue) "
                        "(padrão: 0x00FF00)")
    p.add_argument("--similaridade", type=float, default=0.10, metavar="0..1",
                   help="tolerância da cor removida; maior remove mais "
                        "(padrão: 0.10)")
    p.add_argument("--suavidade", type=float, default=0.02, metavar="0..1",
                   help="suavização da borda (blend); maior = borda mais macia "
                        "(padrão: 0.02)")
    p.add_argument("--sem-audio", action="store_true",
                   help="não inclui o áudio original na saída")
    add_common_args(p)
    args = p.parse_args()

    if not 0.01 <= args.similaridade <= 1.0:
        raise AppletError("--similaridade deve estar entre 0.01 e 1.0")
    if not 0.0 <= args.suavidade <= 1.0:
        raise AppletError("--suavidade deve estar entre 0.0 e 1.0")
    if args.saida and args.formato == "ambos":
        raise AppletError("--saida não pode ser usada com --formato ambos")
    inp = check_input(args.entrada)
    info = probe(inp)
    if not stream_of(info, "video"):
        raise AppletError("a entrada não tem stream de vídeo")
    has_audio = stream_of(info, "audio") is not None and not args.sem_audio
    cor = normalize_color(args.cor)
    filtro = (f"chromakey=color={cor}:similarity={args.similaridade}:"
              f"blend={args.suavidade}")

    formatos = ["webm", "mov"] if args.formato == "ambos" else [args.formato]
    # Validar TODOS os destinos antes de gerar qualquer um: com "ambos",
    # recusar o 2º depois de escrever o 1º deixava efeito parcial.
    destinos = []
    for fmt in formatos:
        ext, codec = FORMATOS[fmt]
        out = check_output(
            args.saida or inp.with_name(f"{inp.stem}-transparente{ext}"),
            args.overwrite, entrada=inp)
        destinos.append((fmt, codec, out))
    saidas = []
    for fmt, codec, out in destinos:
        # format= força o canal alfa no grafo; sem ele o VP9 negocia
        # yuv420p e o alfa do chromakey é descartado silenciosamente.
        pix = "yuva420p" if fmt == "webm" else "yuva444p12le"
        cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp),
               "-vf", f"{filtro},format={pix}"] + codec
        if has_audio:
            cmd += ["-c:a", "libopus", "-b:a", "128k"] if fmt == "webm" \
                else ["-c:a", "pcm_s16le"]
        else:
            cmd += ["-an"]
        cmd += [str(out)]
        run_ffmpeg(cmd, dry_run=args.dry_run)
        saidas.append({"formato": fmt, "arquivo": str(out),
                       "comando": fmt_cmd(cmd)})

    result = {"ok": True, "applet": "chroma-key", "entrada": str(inp),
              "dry_run": args.dry_run, "cor": cor,
              "similaridade": args.similaridade, "suavidade": args.suavidade,
              "audio": has_audio, "saidas": saidas}
    emit(result, args.json,
         [f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {s['arquivo']} "
          f"({s['formato']}, alfa)" for s in saidas])


if __name__ == "__main__":
    main_guard(main)
