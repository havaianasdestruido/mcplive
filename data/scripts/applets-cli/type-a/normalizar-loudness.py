#!/usr/bin/env python3
"""Normaliza loudness para um alvo em LUFS (EBU R128, sem IA).

Dois passes com o filtro `loudnorm`: o primeiro mede (integrated,
true peak, LRA, threshold), o segundo aplica com os valores medidos
(linear quando possível, sem esmagar a dinâmica). Aceita vídeo
(copia o vídeo, só mexe no áudio) ou arquivo só de áudio.
"""
from __future__ import annotations

import argparse
import math
import json
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (AppletError, add_common_args, check_input, check_output,
                     default_output, emit, fmt_cmd, main_guard, probe,
                     require_tools, run_ffmpeg, stream_of, make_parser)

PRESETS = {
    "youtube": -14.0, "spotify": -14.0, "podcast": -16.0,
    "broadcast": -23.0, "tiktok": -14.0, "instagram": -14.0,
}


def measure(inp: Path, alvo: float, tp: float, lra: float) -> dict:
    require_tools("ffmpeg")
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-i", str(inp),
           "-vn", "-af",
           f"loudnorm=I={alvo}:TP={tp}:LRA={lra}:print_format=json",
           "-f", "null", "-"]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AppletError("medição loudnorm falhou:\n" +
                          "\n".join(r.stderr.strip().splitlines()[-8:]))
    m = re.search(r"\{\s*\"input_i\".*?\}", r.stderr, re.S)
    if not m:
        raise AppletError("não achei o JSON de medição do loudnorm na saída")
    return json.loads(m.group(0))


def main() -> None:
    p = make_parser(
        prog="normalizar-loudness.py",
        description="Normaliza o volume para um alvo em LUFS (EBU R128, 2 passes).",
        epilog="Exemplos:\n"
               "  normalizar-loudness.py video.mp4                  # -14 LUFS (YouTube)\n"
               "  normalizar-loudness.py podcast.mp3 --preset podcast\n"
               "  normalizar-loudness.py tv.mp4 --alvo -23 --true-peak -2 --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo ou áudio de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>-loudnorm<ext>)")
    p.add_argument("--preset", choices=sorted(PRESETS),
                   help="alvo pronto: " + ", ".join(
                       f"{k}={v:g} LUFS" for k, v in sorted(PRESETS.items())))
    p.add_argument("--alvo", type=float, metavar="LUFS",
                   help="loudness integrado alvo em LUFS (padrão: -14; "
                        "sobrepõe --preset)")
    p.add_argument("--true-peak", type=float, default=-1.5, metavar="DBTP",
                   help="teto de true peak em dBTP (padrão: -1.5)")
    p.add_argument("--lra", type=float, default=11.0, metavar="LU",
                   help="faixa de loudness alvo (LRA) em LU (padrão: 11)")
    add_common_args(p)
    args = p.parse_args()

    alvo = args.alvo if args.alvo is not None else PRESETS.get(args.preset, -14.0)
    if not -70.0 <= alvo <= -5.0:
        raise AppletError("--alvo deve estar entre -70 e -5 LUFS")
    if not -9.0 <= args.true_peak <= 0.0:
        raise AppletError("--true-peak deve estar entre -9 e 0 dBTP")
    if not 1.0 <= args.lra <= 50.0:
        raise AppletError("--lra deve estar entre 1 e 50 LU")
    inp = check_input(args.entrada)
    info = probe(inp)
    if not stream_of(info, "audio"):
        raise AppletError("a entrada não tem stream de áudio")
    has_video = stream_of(info, "video") is not None
    out = check_output(args.saida or default_output(inp, "-loudnorm"),
                       args.overwrite, entrada=inp)

    med = measure(inp, alvo, args.true_peak, args.lra)
    if not math.isfinite(float(med["input_i"])):
        raise AppletError(
            "áudio em silêncio total (loudness -inf LUFS): não há o que "
            "normalizar; confira se a trilha certa foi escolhida")
    # linear=true só é válido se o ganho não estourar o true peak; o próprio
    # loudnorm decide e reporta em normalization_type quando linear é pedido.
    filtro = (f"loudnorm=I={alvo}:TP={args.true_peak}:LRA={args.lra}:"
              f"measured_I={med['input_i']}:measured_TP={med['input_tp']}:"
              f"measured_LRA={med['input_lra']}:"
              f"measured_thresh={med['input_thresh']}:"
              f"offset={med['target_offset']}:linear=true")
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y", "-i", str(inp)]
    if has_video:
        cmd += ["-c:v", "copy"]
    cmd += ["-af", filtro, "-ar", "48000"]
    ext = out.suffix.lower()
    if ext == ".mp3":
        cmd += ["-c:a", "libmp3lame", "-b:a", "192k"]
    elif ext == ".wav":
        cmd += ["-c:a", "pcm_s16le"]
    elif ext in (".m4a", ".mp4", ".mov", ".mkv"):
        cmd += ["-c:a", "aac", "-b:a", "192k"]
    elif ext == ".flac":
        cmd += ["-c:a", "flac"]
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)

    result = {
        "ok": True, "applet": "normalizar-loudness",
        "entrada": str(inp), "saida": str(out), "dry_run": args.dry_run,
        "alvo_lufs": alvo, "true_peak_dbtp": args.true_peak, "lra_lu": args.lra,
        "medido": {
            "integrado_lufs": float(med["input_i"]),
            "true_peak_dbtp": float(med["input_tp"]),
            "lra_lu": float(med["input_lra"]),
            "threshold_lufs": float(med["input_thresh"]),
        },
        "ganho_aplicado_db": round(alvo - float(med["input_i"]), 2),
        "comando": fmt_cmd(cmd),
    }
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out}",
        f"loudness: {med['input_i']} LUFS -> alvo {alvo:g} LUFS "
        f"(ganho {result['ganho_aplicado_db']:+.2f} dB, TP máx {args.true_peak:g} dBTP)",
    ])


if __name__ == "__main__":
    main_guard(main)
