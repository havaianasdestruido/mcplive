#!/usr/bin/env python3
"""Fade in/out em lote (sem IA, só ffmpeg).

Aplica fade de vídeo (fade) e/ou de áudio (afade) no começo e no fim
de vários arquivos de uma vez. Aceita lista de arquivos e/ou uma pasta
(--pasta, com --recursivo). Um arquivo que falhar não derruba o lote:
o erro entra no relatório e o exit code final é 1 se algo falhou.
"""
from __future__ import annotations

import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (MP4_AUDIO, MP4_VIDEO, AppletError, add_common_args,
                     check_output, duration_of, emit, fmt_cmd, main_guard,
                     probe, run_ffmpeg, stream_of, make_parser)

EXTS_VIDEO = {".mp4", ".mov", ".mkv", ".webm", ".avi", ".m4v"}
EXTS_AUDIO = {".mp3", ".wav", ".m4a", ".flac", ".ogg", ".opus", ".aac"}


def collect(args) -> list[Path]:
    files: list[Path] = []
    for nome in args.entradas:
        p = Path(nome)
        if not p.is_file():
            raise AppletError(f"arquivo de entrada não encontrado: {p}")
        files.append(p)
    if args.pasta:
        pasta = Path(args.pasta)
        if not pasta.is_dir():
            raise AppletError(f"pasta não encontrada: {pasta}")
        glob = pasta.rglob("*") if args.recursivo else pasta.glob("*")
        files += sorted(f for f in glob if f.is_file()
                        and f.suffix.lower() in EXTS_VIDEO | EXTS_AUDIO)
    # remove duplicatas mantendo a ordem
    vistos, unicos = set(), []
    for f in files:
        if f.resolve() not in vistos:
            vistos.add(f.resolve())
            unicos.append(f)
    if not unicos:
        raise AppletError("nenhum arquivo de entrada (passe arquivos ou --pasta)")
    return unicos


def process_one(inp: Path, out: Path, args) -> dict:
    info = probe(inp)
    video, audio = stream_of(info, "video"), stream_of(info, "audio")
    if not video and not audio:
        raise AppletError("sem stream de vídeo nem de áudio")
    duration = duration_of(info)
    fi, fo = args.fade_in, args.fade_out
    if fi + fo >= duration:
        raise AppletError(f"fades ({fi}+{fo}s) >= duração do arquivo "
                          f"({duration:.2f}s)")
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp)]
    if video and not args.so_audio:
        vf = []
        if fi > 0:
            vf.append(f"fade=t=in:st=0:d={fi}")
        if fo > 0:
            vf.append(f"fade=t=out:st={duration - fo:.3f}:d={fo}")
        cmd += ["-vf", ",".join(vf)] + MP4_VIDEO
    elif video:
        cmd += ["-c:v", "copy"]
    if audio and not args.so_video:
        af = []
        if fi > 0:
            af.append(f"afade=t=in:st=0:d={fi}")
        if fo > 0:
            af.append(f"afade=t=out:st={duration - fo:.3f}:d={fo}")
        cmd += ["-af", ",".join(af)]
        ext = out.suffix.lower()
        if ext == ".mp3":
            cmd += ["-c:a", "libmp3lame", "-b:a", "192k"]
        elif ext == ".wav":
            cmd += ["-c:a", "pcm_s16le"]
        else:
            cmd += MP4_AUDIO
    elif audio:
        cmd += ["-c:a", "copy"]
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)
    return {"entrada": str(inp), "saida": str(out), "ok": True,
            "duracao_s": round(duration, 3), "comando": fmt_cmd(cmd)}


def main() -> None:
    p = make_parser(
        prog="fade-lote.py",
        description="Aplica fade in/out (vídeo e áudio) em vários arquivos.",
        epilog="Exemplos:\n"
               "  fade-lote.py a.mp4 b.mp4 c.mp4 --fade-in 0.5 --fade-out 1\n"
               "  fade-lote.py --pasta ./clipes --saida-dir ./prontos --recursivo\n"
               "  fade-lote.py --pasta ./clipes --so-audio --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entradas", nargs="*", help="arquivos de entrada")
    p.add_argument("--pasta", metavar="DIR",
                   help="processa todos os vídeos/áudios desta pasta")
    p.add_argument("--recursivo", action="store_true",
                   help="com --pasta, desce nas subpastas")
    p.add_argument("--saida-dir", metavar="DIR",
                   help="pasta de saída (padrão: ao lado do original, "
                        "com sufixo -fade)")
    p.add_argument("--fade-in", type=float, default=0.5, metavar="SEG",
                   help="duração do fade in em segundos (padrão: 0.5; 0 desliga)")
    p.add_argument("--fade-out", type=float, default=0.5, metavar="SEG",
                   help="duração do fade out em segundos (padrão: 0.5; 0 desliga)")
    grupo = p.add_mutually_exclusive_group()
    grupo.add_argument("--so-video", action="store_true",
                       help="fade só no vídeo (áudio copiado)")
    grupo.add_argument("--so-audio", action="store_true",
                       help="fade só no áudio (vídeo copiado)")
    add_common_args(p)
    args = p.parse_args()

    if args.fade_in < 0 or args.fade_out < 0:
        raise AppletError("--fade-in/--fade-out devem ser >= 0")
    if args.fade_in == 0 and args.fade_out == 0:
        raise AppletError("fade in e out zerados: nada para fazer")
    files = collect(args)
    saida_dir = Path(args.saida_dir) if args.saida_dir else None
    if saida_dir:
        saida_dir.mkdir(parents=True, exist_ok=True)

    resultados, falhas = [], 0
    for inp in files:
        out = (saida_dir / inp.name) if saida_dir else \
            inp.with_name(f"{inp.stem}-fade{inp.suffix}")
        try:
            check_output(out, args.overwrite, entrada=inp)
            resultados.append(process_one(inp, out, args))
        except AppletError as e:
            falhas += 1
            resultados.append({"entrada": str(inp), "saida": str(out),
                               "ok": False, "erro": str(e)})

    result = {"ok": falhas == 0, "applet": "fade-lote",
              "dry_run": args.dry_run, "fade_in_s": args.fade_in,
              "fade_out_s": args.fade_out, "total": len(files),
              "sucessos": len(files) - falhas, "falhas": falhas,
              "arquivos": resultados}
    linhas = [f"{'[dry-run] ' if args.dry_run else ''}"
              f"{'OK  ' if r['ok'] else 'ERRO'} {r['entrada']} -> {r['saida']}"
              + ("" if r["ok"] else f"  ({r['erro']})") for r in resultados]
    linhas.append(f"{len(files) - falhas}/{len(files)} arquivo(s) processado(s)")
    emit(result, args.json, linhas)
    if falhas:
        sys.exit(1)


if __name__ == "__main__":
    main_guard(main)
