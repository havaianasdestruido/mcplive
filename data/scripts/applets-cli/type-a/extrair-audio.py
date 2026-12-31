#!/usr/bin/env python3
"""Extrai a trilha de áudio de um vídeo (sem IA, só ffmpeg).

Formatos: wav (sem perda), flac (sem perda), mp3, m4a/aac, opus, ogg.
Com --copiar, copia o stream original sem re-encodar quando o formato
de saída é compatível com o codec de origem.
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from _common import (AppletError, add_common_args, check_input, check_output,
                     emit, fmt_cmd, main_guard, probe, run_ffmpeg, stream_of, make_parser)

# formato -> (extensão, args de codec, codecs de origem copiáveis)
FORMATOS = {
    "wav": (".wav", ["-c:a", "pcm_s16le"], {"pcm_s16le"}),
    "flac": (".flac", ["-c:a", "flac"], {"flac"}),
    "mp3": (".mp3", ["-c:a", "libmp3lame"], {"mp3"}),
    "m4a": (".m4a", ["-c:a", "aac"], {"aac"}),
    "opus": (".opus", ["-c:a", "libopus"], {"opus"}),
    "ogg": (".ogg", ["-c:a", "libvorbis"], {"vorbis"}),
}
SEM_PERDA = {"wav", "flac"}



def parse_tempo(valor: str | None, flag: str) -> float | None:
    """Segundos ou HH:MM:SS[.mmm] -> float; None se ausente."""
    if valor is None:
        return None
    if re.fullmatch(r"\d+(\.\d+)?", valor):
        return float(valor)
    m = re.fullmatch(r"(\d+):([0-5]\d):([0-5]\d)(\.\d+)?", valor)
    if m:
        return int(m.group(1)) * 3600 + int(m.group(2)) * 60 + \
            int(m.group(3)) + float(m.group(4) or 0)
    raise AppletError(f"{flag} inválido: {valor!r} (use segundos ou HH:MM:SS)")

def main() -> None:
    p = make_parser(
        prog="extrair-audio.py",
        description="Extrai o áudio de um vídeo para wav/flac/mp3/m4a/opus/ogg.",
        epilog="Exemplos:\n"
               "  extrair-audio.py video.mp4                  # video.wav\n"
               "  extrair-audio.py video.mp4 --formato mp3 --bitrate 320k\n"
               "  extrair-audio.py show.mkv --formato m4a --copiar\n"
               "  extrair-audio.py aula.mp4 --inicio 00:01:30 --fim 00:02:00 --json",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("entrada", help="vídeo (ou áudio) de entrada")
    p.add_argument("-o", "--saida", help="saída (padrão: <nome>.<formato>)")
    p.add_argument("--formato", choices=sorted(FORMATOS), default="wav",
                   help="formato de saída (padrão: wav)")
    p.add_argument("--bitrate", metavar="BPS",
                   help="bitrate p/ formatos com perda, ex.: 128k, 192k, 320k "
                        "(padrão: 192k)")
    p.add_argument("--sample-rate", type=int, metavar="HZ",
                   help="taxa de amostragem de saída, ex.: 44100, 48000 "
                        "(padrão: a original)")
    p.add_argument("--canais", type=int, choices=[1, 2], metavar="N",
                   help="1 = mono, 2 = estéreo (padrão: o original)")
    p.add_argument("--inicio", metavar="TEMPO",
                   help="começa neste ponto (segundos ou HH:MM:SS)")
    p.add_argument("--fim", metavar="TEMPO",
                   help="termina neste ponto (segundos ou HH:MM:SS)")
    p.add_argument("--copiar", action="store_true",
                   help="copia o stream sem re-encodar se o codec já for o "
                        "do formato pedido (ignora bitrate/sample-rate/canais)")
    add_common_args(p)
    args = p.parse_args()

    inicio_s = parse_tempo(args.inicio, "--inicio")
    fim_s = parse_tempo(args.fim, "--fim")
    if inicio_s is not None and fim_s is not None and inicio_s >= fim_s:
        raise AppletError(
            f"início --inicio ({args.inicio}) deve ser menor que --fim ({args.fim})")
    inp = check_input(args.entrada)
    info = probe(inp)
    audio = stream_of(info, "audio")
    if not audio:
        raise AppletError("a entrada não tem stream de áudio")
    ext, codec_args, copiaveis = FORMATOS[args.formato]
    out = check_output(args.saida or inp.with_suffix(ext), args.overwrite,
                       entrada=inp)

    copiado = bool(args.copiar and audio.get("codec_name") in copiaveis
                   and not (args.inicio or args.fim))
    cmd = ["ffmpeg", "-hide_banner", "-nostats", "-y"]
    if args.inicio:
        cmd += ["-ss", args.inicio]
    if args.fim:
        cmd += ["-to", args.fim]
    cmd += ["-i", str(inp), "-vn", "-map", "0:a:0"]
    if copiado:
        cmd += ["-c:a", "copy"]
    else:
        cmd += codec_args
        if args.formato not in SEM_PERDA:
            cmd += ["-b:a", args.bitrate or "192k"]
        elif args.bitrate:
            raise AppletError(f"--bitrate não se aplica a {args.formato} (sem perda)")
        if args.sample_rate:
            cmd += ["-ar", str(args.sample_rate)]
        if args.canais:
            cmd += ["-ac", str(args.canais)]
    cmd += [str(out)]
    run_ffmpeg(cmd, dry_run=args.dry_run)

    result = {"ok": True, "applet": "extrair-audio", "entrada": str(inp),
              "saida": str(out), "dry_run": args.dry_run,
              "formato": args.formato, "codec_origem": audio.get("codec_name"),
              "copiado_sem_reencode": copiado, "comando": fmt_cmd(cmd)}
    emit(result, args.json, [
        f"{'[dry-run] ' if args.dry_run else ''}{inp} -> {out} "
        f"({args.formato}{', cópia direta' if copiado else ''})",
    ])


if __name__ == "__main__":
    main_guard(main)
