#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Cortar no beat — pontos de corte nos beats da música (Fase 18).

Biblioteca pronta "cortar no beat" dos scripts Python dentro do editor.
Ela NÃO edita a timeline sozinha: detecta os beats (onsets de energia) de
um arquivo de mídia e emite um **plano JSON** (dry-run) com os beats, os
pontos de corte escolhidos e os segmentos resultantes. Quem aplica é o
runner do editor (um passo de undo nomeado, um ``clip_split`` por ponto)
ou um agente via MCP, usando os frames prontos em ``mcp_equivalent``.

A detecção é a MESMA da tool MCP ``media_analyze`` (``action=beats``),
para script e MCP concordarem: ffmpeg decodifica mono 8 kHz s16le, RMS
por janela de 10 ms, onset = janela cujo RMS salta >= ``sensitivity`` x
sobre a anterior e passa do piso ``min_level``, com gap mínimo entre
onsets. Isso acha batidas percussivas, não uma grade musical de tempo —
fala gera falso positivo, material suave/legato escapa. O plano diz isso
em ``precision`` e ``warnings`` em vez de fingir certeza.

Uso pela linha de comando::

    python3 script.py musica.mp3 --dry-run
    python3 script.py clip.mp4 --every-n-beats 4 --fps 30   # 1 corte/compasso 4/4
    python3 script.py clip.mp4 --sensitivity 1.5 --cut-offset -0.04
    python3 script.py --self-test                            # teste sintético

Uso como biblioteca (runner dentro do editor / MCP)::

    from script import CutOnBeatParams, build_plan
    plan = build_plan("/caminho/clip.mp4",
                      CutOnBeatParams(every_n_beats=2, fps=30))

Só biblioteca padrão do Python; a decodificação é do ffmpeg e a
duração/stream de áudio vêm do ffprobe. Sem ffmpeg/ffprobe no PATH o
erro ensina o que instalar — nunca um plano inventado.

Códigos de saída: 0 ok, 2 parâmetro inválido, 3 ffmpeg/ffprobe ausente
ou falhou, 4 mídia inexistente/sem áudio/ilegível. Erros vão como JSON
em stderr (``{"error": ..., "code": ...}``), legíveis por humano e por
agente.
"""

from __future__ import annotations

import argparse
import array
import dataclasses
import json
import math
import os
import shutil
import statistics
import subprocess
import sys
import tempfile

SAMPLE_RATE = 8000          # igual ao media_analyze beats
WINDOW_SECONDS = 0.01       # 10 ms
WINDOW_SAMPLES = SAMPLE_RATE // 100
PREV_FLOOR = 1e-4           # piso do denominador, igual ao MCP


class BeatCutError(Exception):
    """Erro ensinando: mensagem acionável + código de saída estável."""

    def __init__(self, message: str, exit_code: int, code: str):
        super().__init__(message)
        self.exit_code = exit_code
        self.code = code


@dataclasses.dataclass
class CutOnBeatParams:
    """Parâmetros do script — espelhados 1:1 no manifest.json."""

    sensitivity: float = 2.0      # salto de RMS p/ onset [1.1, 10] (= MCP)
    min_level: float = 0.02       # piso absoluto de RMS do onset (= MCP)
    min_beat_gap: float = 0.15    # gap mínimo entre beats, s (= MCP 150 ms)
    every_n_beats: int = 1        # corta a cada N beats (4 = compasso 4/4)
    start_beat: int = 0           # índice do primeiro beat que vira corte
    min_segment: float = 0.2      # segmento mínimo entre cortes, s
    cut_offset: float = 0.0       # desloca o corte vs. beat (negativo antecipa)
    max_cuts: int = 0             # teto de cortes (0 = sem teto)
    fps: float = 25.0             # só converte s -> frames
    source_in: float = 0.0        # janela do clip trimado, s no fonte
    source_out: float | None = None  # None = fim do arquivo
    dry_run: bool = True

    def validate(self) -> None:
        def bad(msg: str) -> BeatCutError:
            return BeatCutError(msg, 2, "invalid_parameter")

        if not 1.1 <= self.sensitivity <= 10.0:
            raise bad(f"sensitivity={self.sensitivity} fora de [1.1, 10]. "
                      "Menor (ex.: 1.4) acha mais beats; maior, só os fortes.")
        if not 0.001 <= self.min_level <= 0.5:
            raise bad(f"min_level={self.min_level} fora de [0.001, 0.5] "
                      "(RMS normalizado; 0.02 ≈ -34 dBFS).")
        if not 0.03 <= self.min_beat_gap <= 5.0:
            raise bad(f"min_beat_gap={self.min_beat_gap} fora de [0.03, 5] s.")
        if not 1 <= self.every_n_beats <= 64:
            raise bad(f"every_n_beats={self.every_n_beats} fora de [1, 64].")
        if self.start_beat < 0:
            raise bad(f"start_beat={self.start_beat} não pode ser negativo.")
        if not 0.0 <= self.min_segment <= 3600.0:
            raise bad(f"min_segment={self.min_segment} fora de [0, 3600] s.")
        if not -1.0 <= self.cut_offset <= 1.0:
            raise bad(f"cut_offset={self.cut_offset} fora de [-1, 1] s. "
                      "Antecipação típica: -0.03 a -0.06.")
        if self.max_cuts < 0:
            raise bad(f"max_cuts={self.max_cuts} não pode ser negativo (0 = sem teto).")
        if not 1.0 <= self.fps <= 240.0:
            raise bad(f"fps={self.fps} fora de [1, 240].")
        if self.source_in < 0:
            raise bad(f"source_in={self.source_in} não pode ser negativo.")
        if self.source_out is not None and self.source_out <= self.source_in:
            raise bad(f"source_out={self.source_out} precisa ser maior que "
                      f"source_in={self.source_in}.")


# ------------------------------------------------------------------ mídia

def _require(tool: str) -> str:
    path = shutil.which(tool)
    if not path:
        raise BeatCutError(
            f"{tool} não encontrado no PATH. Instale o ffmpeg (traz ffmpeg e "
            "ffprobe) ou aponte o PATH do editor para a pasta dele; sem ele "
            "não há detecção de beats.", 3, "missing_dependency")
    return path


def probe_duration(path: str) -> float:
    """Duração em segundos via ffprobe; confirma stream de áudio."""
    ffprobe = _require("ffprobe")
    if not os.path.isfile(path):
        raise BeatCutError(
            f"Arquivo não existe: {path}. Confira o caminho (vindo da "
            "timeline, é o arquivo-fonte do clip).", 4, "media_not_found")
    proc = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries",
         "format=duration:stream=codec_type", "-of", "json", path],
        capture_output=True, text=True, timeout=60)
    if proc.returncode != 0:
        raise BeatCutError(
            f"ffprobe não conseguiu ler {path}: {proc.stderr.strip()[:300]}",
            4, "media_unreadable")
    try:
        info = json.loads(proc.stdout)
        duration = float(info["format"]["duration"])
    except (ValueError, KeyError, TypeError):
        raise BeatCutError(
            f"ffprobe não achou duração em {path}; arquivo corrompido ou "
            "formato não suportado.", 4, "media_unreadable") from None
    if not any(s.get("codec_type") == "audio" for s in info.get("streams", [])):
        raise BeatCutError(
            f"{path} não tem stream de áudio, então não há beats para "
            "detectar. Use um clip com música/áudio ou confira o arquivo "
            "com media_probe.", 4, "no_audio_stream")
    return duration


def decode_rms(path: str) -> list[float]:
    """RMS por janela de 10 ms, mono 8 kHz — idêntico ao media_analyze."""
    ffmpeg = _require("ffmpeg")
    # NOTE: whole decoded audio is buffered (16 KiB/s at 8 kHz mono);
    # timeout at least bounds a hung/hostile decode. Streaming RMS is
    # the follow-up for multi-hour files.
    proc = subprocess.run(
        [ffmpeg, "-hide_banner", "-nostats", "-v", "error", "-i", path,
         "-vn", "-ac", "1", "-ar", str(SAMPLE_RATE), "-f", "s16le", "-"],
        capture_output=True, timeout=3600)
    if proc.returncode != 0:
        raise BeatCutError(
            f"ffmpeg falhou decodificando {path}: "
            f"{proc.stderr.decode('utf-8', 'replace').strip()[:300]}",
            3, "ffmpeg_failed")
    samples = array.array("h")
    samples.frombytes(proc.stdout[: len(proc.stdout) // 2 * 2])
    if sys.byteorder == "big":
        samples.byteswap()
    if len(samples) < WINDOW_SAMPLES:
        raise BeatCutError(
            f"Sem áudio decodificável em {path} (menos de 10 ms). Confira "
            "se o clip tem stream de áudio com media_probe.",
            4, "no_audio_stream")
    rms = []
    for w in range(len(samples) // WINDOW_SAMPLES):
        chunk = samples[w * WINDOW_SAMPLES:(w + 1) * WINDOW_SAMPLES]
        rms.append(math.sqrt(sum((s / 32768.0) ** 2 for s in chunk)
                             / WINDOW_SAMPLES))
    return rms


# ------------------------------------------------------------------ beats

def detect_beats(rms: list[float], params: CutOnBeatParams) -> list[dict]:
    """Onsets de energia: salto de RMS >= sensitivity sobre a janela anterior."""
    gap_windows = max(1, round(params.min_beat_gap / WINDOW_SECONDS))
    beats = []
    last_window = -10**9
    for w in range(1, len(rms)):
        prev = max(rms[w - 1], PREV_FLOOR)
        if (rms[w] > params.min_level
                and rms[w] / prev >= params.sensitivity
                and w - last_window >= gap_windows):
            last_window = w
            beats.append({
                "index": len(beats),
                "seconds": round(w * WINDOW_SECONDS, 6),
                "frame": round(w * WINDOW_SECONDS * params.fps),
                "strength": round(rms[w] / prev, 4),
                "level": round(rms[w], 6),
            })
    return beats


def estimate_tempo(beats: list[dict]) -> dict | None:
    """BPM pela mediana do intervalo entre beats (pode ser subdivisão)."""
    if len(beats) < 2:
        return None
    intervals = [b["seconds"] - a["seconds"]
                 for a, b in zip(beats, beats[1:]) if b["seconds"] > a["seconds"]]
    if not intervals:
        return None
    median = statistics.median(intervals)
    return {
        "bpm": round(60.0 / median, 2),
        "median_interval_seconds": round(median, 6),
        "note": "Mediana do intervalo entre onsets detectados; se a "
                "detecção pegou subdivisões (colcheias/semicolcheias), o "
                "BPM sai múltiplo do tempo musical — confira com "
                "every_n_beats.",
    }


def select_cuts(beats: list[dict], params: CutOnBeatParams,
                window_start: float, window_end: float,
                warnings: list[str]) -> list[dict]:
    """Escolhe os beats que viram corte, já com offset e regras de segmento."""
    in_window = [b for b in beats
                 if window_start <= b["seconds"] + params.cut_offset < window_end]
    chosen = in_window[params.start_beat::params.every_n_beats]
    if params.start_beat and not chosen and in_window:
        warnings.append(
            f"start_beat={params.start_beat} passou do último beat da janela "
            f"({len(in_window)} beats); nenhum corte escolhido. Baixe start_beat.")
    cuts: list[dict] = []
    prev_cut = window_start
    dropped_close = 0
    for beat in chosen:
        at = beat["seconds"] + params.cut_offset
        if at - prev_cut < params.min_segment:
            dropped_close += 1
            continue
        frame = round(at * params.fps)
        if cuts and frame <= cuts[-1]["frame"]:
            dropped_close += 1  # dois cortes no mesmo frame: fica o primeiro
            continue
        cuts.append({
            "seconds": round(at, 6),
            "frame": frame,
            "beat_index": beat["index"],
            "beat_seconds": beat["seconds"],
            "strength": beat["strength"],
        })
        prev_cut = at
        if params.max_cuts and len(cuts) >= params.max_cuts:
            warnings.append(f"max_cuts={params.max_cuts} atingido; beats "
                            "seguintes ficaram fora do plano.")
            break
    # Cauda curta demais: o último corte criaria um micro-segmento final.
    while cuts and window_end - cuts[-1]["seconds"] < params.min_segment:
        cuts.pop()
        dropped_close += 1
    if dropped_close:
        warnings.append(
            f"{dropped_close} corte(s) descartado(s) por min_segment="
            f"{params.min_segment}s (segmento curto demais ou mesmo frame). "
            "Baixe min_segment ou suba every_n_beats para espaçar.")
    return cuts


# ------------------------------------------------------------------ plano

def build_plan(path: str, params: CutOnBeatParams | None = None) -> dict:
    """Plano JSON completo (dry-run). Nunca edita timeline nem arquivo."""
    params = params or CutOnBeatParams()
    params.validate()
    duration = probe_duration(path)
    window_start = params.source_in
    window_end = duration if params.source_out is None else min(params.source_out, duration)
    if window_start >= duration:
        raise BeatCutError(
            f"source_in={window_start}s está além da duração do arquivo "
            f"({duration:.3f}s); nenhum beat cabe na janela.",
            2, "invalid_parameter")

    beats = detect_beats(decode_rms(path), params)
    warnings: list[str] = []
    if not beats:
        warnings.append(
            "Nenhum beat detectado. Baixe sensitivity (ex.: 1.4) ou "
            "min_level, ou o áudio é fala/ambiente sem batidas percussivas.")
    cuts = select_cuts(beats, params, window_start, window_end, warnings)
    if beats and not cuts and not warnings:
        warnings.append("Beats detectados, mas nenhum virou corte com os "
                        "parâmetros atuais (every_n_beats/start_beat/"
                        "min_segment/janela).")

    bounds = [window_start] + [c["seconds"] for c in cuts] + [window_end]
    segments = [{
        "start": round(a, 6), "end": round(b, 6),
        "start_frame": round(a * params.fps), "end_frame": round(b * params.fps),
        "duration": round(b - a, 6),
    } for a, b in zip(bounds, bounds[1:])]

    return {
        "schema_version": 1,
        "script": "cut-on-beat",
        "applied": False,
        "dry_run": params.dry_run,
        "source": path,
        "duration_seconds": round(duration, 6),
        "window": {"source_in": window_start, "source_out": round(window_end, 6)},
        "parameters": dataclasses.asdict(params),
        "precision": "Onsets de energia a 10 ms (batidas percussivas), não "
                     "uma grade de tempo musical; falso positivo em fala e "
                     "falha em material suave/legato. Mesma detecção do "
                     "media_analyze beats.",
        "tempo": estimate_tempo(beats),
        "beats": beats,
        "cut_points": cuts,
        "segments": segments,
        "totals": {
            "beats": len(beats),
            "cuts": len(cuts),
            "segments": len(segments),
        },
        "warnings": warnings,
        "mcp_equivalent": {
            "detect": {"tool": "media_analyze",
                       "arguments": {"action": "beats",
                                     "sensitivity": params.sensitivity}},
            "apply": {
                "tool": "clip_split",
                "note": "Um clip_split por cut_point, no frame indicado "
                        "(somar a posição do clip na timeline e subtrair o "
                        "in-point, se o clip estiver trimado). Aplicar é do "
                        "runner/MCP, num passo de undo nomeado; este script "
                        "só emite o plano.",
                "split_frames": [c["frame"] for c in cuts],
            },
        },
    }


# ------------------------------------------------------------------ teste

def self_test() -> dict:
    """WAV sintético: 8 batidas a cada 0,5 s (120 BPM) a partir de 0,25 s."""
    import wave
    rate, total = 44100, 4.0
    bursts = [0.25 + 0.5 * i for i in range(8)]
    frames = bytearray()
    for n in range(int(rate * total)):
        t = n / rate
        sample = 0.0
        for start in bursts:
            if start <= t < start + 0.08:  # burst percussivo de 80 ms
                sample = 0.9 * math.sin(2 * math.pi * 220 * (t - start))
                break
        frames += int(sample * 32767).to_bytes(2, "little", signed=True)
    with tempfile.TemporaryDirectory() as tmp:
        wav = os.path.join(tmp, "beats.wav")
        with wave.open(wav, "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(rate)
            wf.writeframes(bytes(frames))
        plan = build_plan(wav, CutOnBeatParams(fps=25))
        plan_every2 = build_plan(wav, CutOnBeatParams(fps=25, every_n_beats=2))

    detected = [b["seconds"] for b in plan["beats"]]
    assert len(detected) == len(bursts), f"beats {detected} != {bursts}"
    for got, want in zip(detected, bursts):
        assert abs(got - want) <= 0.02, f"beat {got} longe de {want}"
    assert plan["tempo"] and abs(plan["tempo"]["bpm"] - 120.0) < 2.0, plan["tempo"]
    assert plan["totals"]["cuts"] == 8, plan["totals"]
    assert plan_every2["totals"]["cuts"] == 4, plan_every2["totals"]
    assert [c["seconds"] for c in plan_every2["cut_points"]] == \
        [c["seconds"] for c in plan["cut_points"][::2]]
    return {
        "self_test": "pass",
        "expected_beats": bursts,
        "detected_beats": detected,
        "tempo_bpm": plan["tempo"]["bpm"],
        "cuts_every_beat": plan["totals"]["cuts"],
        "cuts_every_2_beats": plan_every2["totals"]["cuts"],
        "cut_frames_fps25": plan["mcp_equivalent"]["apply"]["split_frames"],
    }


# ------------------------------------------------------------------ CLI

def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="cut-on-beat",
        description="Detecta beats e emite o plano JSON de pontos de corte "
                    "(dry-run; quem aplica é o runner do editor/MCP).")
    parser.add_argument("source", nargs="?", help="arquivo de mídia (áudio ou vídeo com áudio)")
    parser.add_argument("--sensitivity", type=float, default=2.0,
                        help="salto de RMS p/ onset [1.1, 10] (padrão 2.0; menor = mais beats)")
    parser.add_argument("--min-level", type=float, default=0.02,
                        help="piso absoluto de RMS do onset (padrão 0.02)")
    parser.add_argument("--min-beat-gap", type=float, default=0.15,
                        help="gap mínimo entre beats, s (padrão 0.15)")
    parser.add_argument("--every-n-beats", type=int, default=1,
                        help="corta a cada N beats (padrão 1; 4 = compasso 4/4)")
    parser.add_argument("--start-beat", type=int, default=0,
                        help="índice do primeiro beat que vira corte (padrão 0)")
    parser.add_argument("--min-segment", type=float, default=0.2,
                        help="segmento mínimo entre cortes, s (padrão 0.2)")
    parser.add_argument("--cut-offset", type=float, default=0.0,
                        help="desloca o corte vs. beat, s (negativo antecipa; padrão 0)")
    parser.add_argument("--max-cuts", type=int, default=0,
                        help="teto de cortes (padrão 0 = sem teto)")
    parser.add_argument("--fps", type=float, default=25.0,
                        help="FPS do projeto p/ converter s em frames (padrão 25)")
    parser.add_argument("--source-in", type=float, default=0.0,
                        help="início da janela no fonte, s (padrão 0)")
    parser.add_argument("--source-out", type=float, default=None,
                        help="fim da janela no fonte, s (padrão: fim do arquivo)")
    parser.add_argument("--dry-run", action="store_true", default=True,
                        help="só plano JSON (padrão; o script nunca aplica)")
    parser.add_argument("--self-test", action="store_true",
                        help="teste sintético com batidas geradas na hora")
    args = parser.parse_args(argv)
    try:
        if args.self_test:
            print(json.dumps(self_test(), indent=2, ensure_ascii=False))
            return 0
        if not args.source:
            parser.error("informe o arquivo de mídia ou use --self-test")
        params = CutOnBeatParams(
            sensitivity=args.sensitivity, min_level=args.min_level,
            min_beat_gap=args.min_beat_gap, every_n_beats=args.every_n_beats,
            start_beat=args.start_beat, min_segment=args.min_segment,
            cut_offset=args.cut_offset, max_cuts=args.max_cuts, fps=args.fps,
            source_in=args.source_in, source_out=args.source_out,
            dry_run=args.dry_run)
        print(json.dumps(build_plan(args.source, params),
                         indent=2, ensure_ascii=False))
        return 0
    except BeatCutError as err:
        print(json.dumps({"error": str(err), "code": err.code},
                         ensure_ascii=False), file=sys.stderr)
        return err.exit_code


if __name__ == "__main__":
    sys.exit(main())
