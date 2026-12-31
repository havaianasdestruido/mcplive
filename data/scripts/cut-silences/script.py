#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Cortar silêncios — plano de cortes via ffmpeg ``silencedetect`` (Fase 18).

Este script é a biblioteca pronta "cortar silêncios" dos scripts Python
dentro do editor. Ele NÃO edita a timeline sozinho: detecta os silêncios
de um arquivo de mídia e emite um **plano JSON** (dry-run) com os trechos
a remover e os trechos a manter. Quem aplica é o runner do editor (um
passo de undo nomeado) ou a tool MCP ``edit_workflow``
(``action=remove_silences``), que aceita exatamente os ``silence_ranges``
em frames que o plano já traz prontos em ``mcp_equivalent``.

Uso pela linha de comando::

    python3 script.py entrada.mp4 --dry-run
    python3 script.py entrada.wav --threshold-db -35 --min-silence 0.4 \
        --padding-before 0.12 --padding-after 0.05 --fps 30
    python3 script.py entrada.mp4 --hard-cut        # corte seco, sem respiro
    python3 script.py --self-test                   # teste sintético

Uso como biblioteca (runner dentro do editor / MCP)::

    from script import CutSilencesParams, build_plan
    plan = build_plan("/caminho/clip.mp4",
                      CutSilencesParams(threshold_db=-38, padding_before=0.1))

Só biblioteca padrão do Python; a detecção é do ffmpeg (``silencedetect``)
e a duração/stream de áudio vêm do ffprobe. Sem ffmpeg/ffprobe no PATH o
erro ensina o que instalar — nunca um plano inventado.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import asdict, dataclass
from pathlib import Path

SCRIPT_ID = "cut-silences"
PLAN_SCHEMA_VERSION = 1

# Faixas válidas — as mesmas do edit_workflow remove_silences (noise_db
# em [-90, 0], default -40) para humano e agente usarem os mesmos números.
THRESHOLD_DB_RANGE = (-90.0, 0.0)
MIN_SILENCE_RANGE = (0.01, 3600.0)
PADDING_RANGE = (0.0, 60.0)
FPS_RANGE = (1.0, 240.0)

_SILENCE_START_RE = re.compile(r"silence_start:\s*(-?[0-9]+(?:\.[0-9]+)?)")
_SILENCE_END_RE = re.compile(r"silence_end:\s*(-?[0-9]+(?:\.[0-9]+)?)")


class CutSilencesError(Exception):
    """Erro acionável: a mensagem ensina o próximo passo.

    ``exit_code``: 2 = parâmetro inválido, 3 = ffmpeg/ffprobe ausente ou
    falhou, 4 = mídia sem áudio / ilegível.
    """

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


@dataclass
class CutSilencesParams:
    """Parâmetros configuráveis (espelhados em manifest.json).

    threshold_db:   limiar de detecção em dB. Abaixo dele é silêncio.
                    Mais alto (ex.: -30) = mais coisa conta como silêncio;
                    mais baixo (ex.: -55) = só silêncio quase digital.
    min_silence:    duração mínima (s) para um silêncio valer corte.
                    Pausas curtas de respiração da fala ficam de fora.
    padding_before: respiro (s) mantido no fim do silêncio, logo ANTES
                    da fala voltar. Evita cortar o ataque da palavra.
    padding_after:  respiro (s) mantido no começo do silêncio, logo
                    DEPOIS da fala acabar. Evita cortar a cauda/reverb.
    hard_cut:       corte seco — zera os dois respiros (ganha de
                    padding_before/padding_after). Ritmo máximo, risco
                    de join abrupto.
    min_keep:       trecho mantido mínimo (s) entre dois cortes; ilhas
                    de som mais curtas que isso são absorvidas pelo
                    corte (evita micro-cortes picotando a fala).
    fps:            fps do projeto, só para converter o plano em frames
                    inteiros (segundos são a fonte da verdade).
    source_in/out:  janela do arquivo-fonte a considerar (s), para clip
                    já trimado na timeline. None = arquivo inteiro.
    dry_run:        True (padrão) = só plano, nada é aplicado. Este
                    script nunca aplica; o campo viaja no plano para o
                    runner/MCP saberem que é proposta, não edição feita.
    """

    threshold_db: float = -40.0
    min_silence: float = 0.5
    padding_before: float = 0.08
    padding_after: float = 0.08
    hard_cut: bool = False
    min_keep: float = 0.0
    fps: float = 25.0
    source_in: float = 0.0
    source_out: float | None = None
    dry_run: bool = True

    def validate(self) -> None:
        def _check(name: str, value: float, lo: float, hi: float, unit: str) -> None:
            if not math.isfinite(value) or not lo <= value <= hi:
                raise CutSilencesError(
                    f"{name} deve estar em [{lo:g}, {hi:g}] {unit}, recebido {value!r}. "
                    f"Veja manifest.json/README.md para o significado de cada parâmetro."
                )

        _check("threshold_db", self.threshold_db, *THRESHOLD_DB_RANGE, "dB")
        _check("min_silence", self.min_silence, *MIN_SILENCE_RANGE, "s")
        _check("padding_before", self.padding_before, *PADDING_RANGE, "s")
        _check("padding_after", self.padding_after, *PADDING_RANGE, "s")
        _check("min_keep", self.min_keep, 0.0, 3600.0, "s")
        _check("fps", self.fps, *FPS_RANGE, "fps")
        if not math.isfinite(self.source_in) or self.source_in < 0:
            raise CutSilencesError(f"source_in deve ser >= 0 s, recebido {self.source_in!r}.")
        if self.source_out is not None and (
            not math.isfinite(self.source_out) or self.source_out <= self.source_in
        ):
            raise CutSilencesError(
                f"source_out deve ser > source_in ({self.source_in:g} s), "
                f"recebido {self.source_out!r}."
            )

    @property
    def effective_padding_before(self) -> float:
        return 0.0 if self.hard_cut else self.padding_before

    @property
    def effective_padding_after(self) -> float:
        return 0.0 if self.hard_cut else self.padding_after


# ---------------------------------------------------------------- detecção


def parse_silencedetect(stderr_text: str, duration: float) -> list[tuple[float, float]]:
    """Extrai [(start, end)] em segundos do log do silencedetect.

    Silêncio que corre até o fim do arquivo tem ``silence_start`` sem
    ``silence_end``: fecha em ``duration``. Tempos são clampados a
    [0, duration] e intervalos vazios/invertidos são descartados.
    """
    ranges: list[tuple[float, float]] = []
    pending_start: float | None = None
    for line in stderr_text.splitlines():
        start_match = _SILENCE_START_RE.search(line)
        if start_match:
            pending_start = float(start_match.group(1))
            continue
        end_match = _SILENCE_END_RE.search(line)
        if end_match and pending_start is not None:
            ranges.append((pending_start, float(end_match.group(1))))
            pending_start = None
    if pending_start is not None:
        ranges.append((pending_start, duration))

    clamped: list[tuple[float, float]] = []
    for start, end in ranges:
        start = min(max(start, 0.0), duration)
        end = min(max(end, 0.0), duration)
        if end > start:
            clamped.append((start, end))
    clamped.sort()
    return clamped


def _require_tool(name: str) -> str:
    path = shutil.which(name)
    if path is None:
        raise CutSilencesError(
            f"{name} não encontrado no PATH; cortar silêncios precisa do ffmpeg "
            f"(filtro silencedetect) e do ffprobe. Instale o ffmpeg do seu sistema "
            f"e tente de novo — nenhum plano foi gerado.",
            exit_code=3,
        )
    return path


def probe_media(path: str) -> tuple[float, bool]:
    """(duração em segundos, tem stream de áudio) via ffprobe."""
    ffprobe = _require_tool("ffprobe")
    proc = subprocess.run(
        [
            ffprobe, "-v", "error", "-show_entries",
            "format=duration:stream=codec_type", "-of", "json", path,
        ],
        capture_output=True, text=True, timeout=60,
    )
    if proc.returncode != 0:
        raise CutSilencesError(
            f"ffprobe não conseguiu ler {path!r}: {proc.stderr.strip() or 'erro desconhecido'}. "
            f"Confira se o arquivo existe e é mídia válida (media_probe no MCP ajuda).",
            exit_code=4,
        )
    try:
        data = json.loads(proc.stdout)
        duration = float(data["format"]["duration"])
    except (KeyError, TypeError, ValueError) as exc:
        raise CutSilencesError(
            f"ffprobe não reportou duração para {path!r}; mídia ilegível ou sem duração.",
            exit_code=4,
        ) from exc
    has_audio = any(
        stream.get("codec_type") == "audio" for stream in data.get("streams", [])
    )
    return duration, has_audio


def detect_silences(path: str, params: CutSilencesParams, duration: float) -> list[tuple[float, float]]:
    """Roda ffmpeg silencedetect; devolve silêncios em segundos do fonte."""
    ffmpeg = _require_tool("ffmpeg")
    audio_filter = f"silencedetect=noise={params.threshold_db:.1f}dB:d={params.min_silence:.3f}"
    try:
        proc = subprocess.run(
            [
                ffmpeg, "-hide_banner", "-nostats", "-i", path, "-vn",
                "-af", audio_filter, "-f", "null", "-",
            ],
            capture_output=True, text=True, timeout=3600,
        )
    except subprocess.TimeoutExpired as exc:
        raise CutSilencesError(
            f"ffmpeg silencedetect estourou o timeout em {path!r}. "
            f"Divida o arquivo ou rode num trecho (source_in/source_out) menor.",
            exit_code=3,
        ) from exc
    if proc.returncode != 0:
        tail = proc.stderr.strip().splitlines()[-1:] or ["erro desconhecido"]
        raise CutSilencesError(
            f"ffmpeg falhou detectando silêncio em {path!r}: {tail[0]}",
            exit_code=3,
        )
    return parse_silencedetect(proc.stderr, duration)


# ------------------------------------------------------------------- plano


def _merge(ranges: list[tuple[float, float]]) -> list[tuple[float, float]]:
    merged: list[tuple[float, float]] = []
    for start, end in sorted(ranges):
        if merged and start <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], end))
        else:
            merged.append((start, end))
    return merged


def plan_cuts(
    silences: list[tuple[float, float]],
    window_start: float,
    window_end: float,
    params: CutSilencesParams,
) -> tuple[list[tuple[float, float]], list[str]]:
    """Silêncios detectados -> cortes (respiro aplicado, janela clampada).

    Respiro só existe do lado onde há fala: silêncio no começo da janela
    corta desde o início (só sobra o respiro antes da fala voltar) e
    silêncio no fim corta até o fim (só sobra o respiro depois da fala).
    Corte que o respiro engole inteiro é descartado com aviso.
    """
    warnings: list[str] = []
    pad_before = params.effective_padding_before
    pad_after = params.effective_padding_after
    cuts: list[tuple[float, float]] = []
    for start, end in silences:
        start = max(start, window_start)
        end = min(end, window_end)
        if end <= start:
            continue
        cut_start = start if start <= window_start else start + pad_after
        cut_end = end if end >= window_end else end - pad_before
        if cut_end > cut_start:
            cuts.append((cut_start, cut_end))
        else:
            warnings.append(
                f"Silêncio {start:.3f}–{end:.3f}s não virou corte: o respiro "
                f"({pad_after:g}s depois + {pad_before:g}s antes) cobre ele inteiro. "
                f"Diminua o respiro ou use hard_cut para cortar mesmo assim."
            )
    cuts = _merge(cuts)

    if params.min_keep > 0 and len(cuts) > 1:
        absorbed: list[tuple[float, float]] = [cuts[0]]
        for start, end in cuts[1:]:
            gap = start - absorbed[-1][1]
            if gap < params.min_keep:
                absorbed[-1] = (absorbed[-1][0], end)
                warnings.append(
                    f"Trecho mantido de {gap:.3f}s absorvido pelo corte "
                    f"(min_keep={params.min_keep:g}s)."
                )
            else:
                absorbed.append((start, end))
        cuts = absorbed
    return cuts, warnings


def _segment(start: float, end: float, fps: float) -> dict:
    return {
        "start_seconds": round(start, 6),
        "end_seconds": round(end, 6),
        "duration_seconds": round(end - start, 6),
        "start_frame": int(round(start * fps)),
        "end_frame": int(round(end * fps)),
    }


def build_plan(path: str, params: CutSilencesParams | None = None) -> dict:
    """Plano JSON completo (dry-run) para cortar os silêncios de ``path``.

    Tempos em segundos do arquivo-fonte; frames = round(segundos * fps),
    a mesma conversão do edit_workflow. Aplicar é do runner/MCP: o plano
    traz ``mcp_equivalent`` com os argumentos prontos.
    """
    params = params or CutSilencesParams()
    params.validate()
    if not Path(path).is_file():
        raise CutSilencesError(
            f"Arquivo não encontrado: {path!r}. Passe o caminho da mídia no disco "
            f"(clip do bin relinkado, se vier da timeline).",
            exit_code=4,
        )
    duration, has_audio = probe_media(path)
    if not has_audio:
        raise CutSilencesError(
            f"{path!r} não tem stream de áudio, então não há silêncio para detectar. "
            f"Use um clip de áudio/AV (media_probe confirma os streams).",
            exit_code=4,
        )

    window_start = params.source_in
    window_end = duration if params.source_out is None else min(params.source_out, duration)
    if window_start >= duration:
        raise CutSilencesError(
            f"source_in ({window_start:g}s) está além da duração do arquivo "
            f"({duration:.3f}s); nada para analisar."
        )

    silences = detect_silences(path, params, duration)
    cuts, warnings = plan_cuts(silences, window_start, window_end, params)

    keep: list[tuple[float, float]] = []
    cursor = window_start
    for start, end in cuts:
        if start > cursor:
            keep.append((cursor, start))
        cursor = max(cursor, end)
    if cursor < window_end:
        keep.append((cursor, window_end))

    window_duration = window_end - window_start
    removed = sum(end - start for start, end in cuts)
    if not cuts:
        warnings.append(
            f"Nenhum corte no plano: nenhum silêncio de >= {params.min_silence:g}s "
            f"abaixo de {params.threshold_db:g} dB sobreviveu ao respiro. "
            f"Suba threshold_db (ex.: -30) ou baixe min_silence para pegar mais."
        )

    echoed = asdict(params)
    echoed["effective_padding_before"] = params.effective_padding_before
    echoed["effective_padding_after"] = params.effective_padding_after

    return {
        "schema_version": PLAN_SCHEMA_VERSION,
        "script": SCRIPT_ID,
        "dry_run": params.dry_run,
        "applied": False,
        "input": path,
        "duration_seconds": round(duration, 6),
        "window": {
            "start_seconds": round(window_start, 6),
            "end_seconds": round(window_end, 6),
            "duration_seconds": round(window_duration, 6),
        },
        "params": echoed,
        "detected_silences": [_segment(s, e, params.fps) for s, e in silences
                              if e > window_start and s < window_end],
        "cuts": [_segment(s, e, params.fps) for s, e in cuts],
        "keep_segments": [_segment(s, e, params.fps) for s, e in keep],
        "totals": {
            "cut_count": len(cuts),
            "removed_seconds": round(removed, 6),
            "kept_seconds": round(window_duration - removed, 6),
            "removed_frames": int(round(removed * params.fps)),
        },
        "mcp_equivalent": {
            "tool": "edit_workflow",
            "arguments": {
                "action": "remove_silences",
                "dry_run": True,
                "silence_ranges": [
                    {"from": int(round(s * params.fps)), "to": int(round(e * params.fps))}
                    for s, e in cuts
                ],
                "padding_frames": 0,
            },
            "note": (
                "silence_ranges já vêm com o respiro aplicado (padding_frames=0) e em "
                "frames do fonte a fps=params.fps; o runner soma a posição do clip e "
                "subtrai o in-point antes de aplicar, num passo de undo nomeado. "
                "Alternativa detect:true usa noise_db=threshold_db e "
                "min_frames=round(min_silence*fps), mas só com respiro simétrico."
            ),
        },
        "warnings": warnings,
    }


# -------------------------------------------------------------- self-test


def self_test() -> dict:
    """Teste sintético: tom 1s + silêncio 2s + tom 1s + silêncio 1,5s + tom 1s.

    Confere o plano com respiro (cortes encolhidos 0,1s de cada lado) e
    com corte seco (cortes = silêncios inteiros). Tolerância de 0,05s
    para a quantização do silencedetect.
    """
    ffmpeg = _require_tool("ffmpeg")
    with tempfile.TemporaryDirectory(prefix="cut-silences-test-") as tmp:
        wav = str(Path(tmp) / "synthetic.wav")
        parts = []
        for kind, seconds in [("tone", 1.0), ("silence", 2.0), ("tone", 1.0),
                              ("silence", 1.5), ("tone", 1.0)]:
            parts.append((kind, seconds))
        inputs: list[str] = []
        filters: list[str] = []
        for index, (kind, seconds) in enumerate(parts):
            source = (
                f"sine=frequency=440:sample_rate=48000:duration={seconds}"
                if kind == "tone"
                else f"anullsrc=channel_layout=mono:sample_rate=48000"
            )
            inputs += ["-f", "lavfi", "-t", str(seconds), "-i", source]
            filters.append(f"[{index}:a]")
        proc = subprocess.run(
            [ffmpeg, "-hide_banner", "-nostats", "-y", *inputs,
             "-filter_complex", "".join(filters) + f"concat=n={len(parts)}:v=0:a=1[out]",
             "-map", "[out]", wav],
            capture_output=True, text=True, timeout=120,
        )
        if proc.returncode != 0:
            raise CutSilencesError(
                f"self-test: ffmpeg não gerou o WAV sintético: {proc.stderr.strip()[-300:]}",
                exit_code=3,
            )

        def check(label: str, plan: dict, expected: list[tuple[float, float]]) -> None:
            got = [(c["start_seconds"], c["end_seconds"]) for c in plan["cuts"]]
            ok = len(got) == len(expected) and all(
                abs(g[0] - e[0]) <= 0.05 and abs(g[1] - e[1]) <= 0.05
                for g, e in zip(got, expected)
            )
            if not ok:
                raise CutSilencesError(
                    f"self-test {label}: cortes {got} != esperado {expected} (±0.05s).",
                    exit_code=1,
                )

        with_padding = build_plan(
            wav, CutSilencesParams(padding_before=0.1, padding_after=0.1)
        )
        check("respiro", with_padding, [(1.1, 2.9), (4.1, 5.4)])
        hard = build_plan(wav, CutSilencesParams(hard_cut=True))
        check("corte seco", hard, [(1.0, 3.0), (4.0, 5.5)])

        return {
            "self_test": "pass",
            "synthetic": "tone 1s + silence 2s + tone 1s + silence 1.5s + tone 1s (6.5s)",
            "cuts_with_padding_0.1": [
                [c["start_seconds"], c["end_seconds"]] for c in with_padding["cuts"]
            ],
            "cuts_hard_cut": [
                [c["start_seconds"], c["end_seconds"]] for c in hard["cuts"]
            ],
            "removed_seconds_with_padding": with_padding["totals"]["removed_seconds"],
            "removed_seconds_hard_cut": hard["totals"]["removed_seconds"],
        }


# -------------------------------------------------------------------- CLI


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="cut-silences",
        description="Detecta silêncios (ffmpeg silencedetect) e emite o plano "
                    "JSON de cortes (dry-run). Não edita nada sozinho.",
    )
    parser.add_argument("input", nargs="?", help="arquivo de mídia (áudio ou vídeo com áudio)")
    parser.add_argument("--threshold-db", "--noise-db", type=float, default=-40.0,
                        help="limiar de silêncio em dB [-90, 0] (padrão -40; "
                             "mais alto = mais silêncio detectado)")
    parser.add_argument("--min-silence", type=float, default=0.5,
                        help="duração mínima do silêncio em segundos (padrão 0.5)")
    parser.add_argument("--padding", type=float, default=None,
                        help="respiro simétrico em segundos (atalho para "
                             "--padding-before/--padding-after iguais)")
    parser.add_argument("--padding-before", type=float, default=None,
                        help="respiro mantido antes da fala voltar, em s (padrão 0.08)")
    parser.add_argument("--padding-after", type=float, default=None,
                        help="respiro mantido depois da fala acabar, em s (padrão 0.08)")
    parser.add_argument("--hard-cut", "--corte-seco", action="store_true",
                        help="corte seco: zera os respiros")
    parser.add_argument("--min-keep", type=float, default=0.0,
                        help="trecho mantido mínimo entre cortes, em s (padrão 0)")
    parser.add_argument("--fps", type=float, default=25.0,
                        help="fps do projeto para converter em frames (padrão 25)")
    parser.add_argument("--source-in", type=float, default=0.0,
                        help="início da janela no fonte, em s (padrão 0)")
    parser.add_argument("--source-out", type=float, default=None,
                        help="fim da janela no fonte, em s (padrão: fim do arquivo)")
    parser.add_argument("--dry-run", action="store_true", default=True,
                        help="só plano JSON, nada aplicado (padrão; este script "
                             "nunca aplica — quem aplica é o runner/MCP)")
    parser.add_argument("--self-test", action="store_true",
                        help="roda o teste sintético (tom+silêncio) e sai")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = _build_parser().parse_args(argv)
    try:
        if args.self_test:
            print(json.dumps(self_test(), indent=2, ensure_ascii=False))
            return 0
        if not args.input:
            raise CutSilencesError(
                "Falta o arquivo de entrada. Ex.: script.py clip.mp4 --dry-run "
                "(ou --self-test para o teste sintético)."
            )
        padding_before = 0.08 if args.padding is None else args.padding
        padding_after = padding_before
        if args.padding_before is not None:
            padding_before = args.padding_before
        if args.padding_after is not None:
            padding_after = args.padding_after
        params = CutSilencesParams(
            threshold_db=args.threshold_db,
            min_silence=args.min_silence,
            padding_before=padding_before,
            padding_after=padding_after,
            hard_cut=args.hard_cut,
            min_keep=args.min_keep,
            fps=args.fps,
            source_in=args.source_in,
            source_out=args.source_out,
            dry_run=True,
        )
        print(json.dumps(build_plan(args.input, params), indent=2, ensure_ascii=False))
        return 0
    except CutSilencesError as exc:
        print(json.dumps({"error": str(exc), "script": SCRIPT_ID},
                         ensure_ascii=False), file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    sys.exit(main())
