#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Velocidade dos clips (Fase 22, utilitários 2).

Applet Python sem IA: muda a velocidade de um ou vários clips com
matemática pura, em três modos:

* ``factor``          multiplicador direto (2 = dobro, 0.5 = metade,
                      negativo = reverso).
* ``target-duration`` cada clip termina com a duração alvo (s).
* ``fit-total``       o conjunto inteiro cabe no total alvo (s), com um
                      fator único — o "cabe em 25 s?" dos Reels.

Fluxo dos applets da Fase 22: **seletor nativo** entrega os clips
(``--clips-json``: clip_id, duration_frames, start_frame/track_id
opcionais), **parâmetros um por vez** (``--wizard``), **confirmação
final** com ``confirm_token``. O script não edita a timeline: o plano
traz duração nova por clip, delta total em frames, avisos de colisão
com o vizinho e as chamadas ``clip_edit`` prontas para um
``timeline_batch`` (um passo de undo) que o runner/MCP executa após a
confirmação. Mesma faixa do clip_edit: speed em [-100, 100], sem zero.

Uso::

    python3 script.py --clips-json selecao.json --factor 2
    python3 script.py --clips-json selecao.json --mode fit-total --target-duration-s 25
    python3 script.py --wizard
    python3 script.py --self-test

Só biblioteca padrão.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

SCRIPT_ID = "clip-speed"
PLAN_SCHEMA_VERSION = 1

MODES = ("factor", "target-duration", "fit-total")
SPEED_RANGE = (-100.0, 100.0)          # igual ao clip_edit
DERIVED_FACTOR_RANGE = (0.05, 20.0)    # fator calculado (modos por duração)
FPS_RANGE = (1.0, 240.0)


class SpeedError(Exception):
    """Erro acionável. exit_code: 2 parâmetro, 4 entrada/seleção."""

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


@dataclass
class SpeedParams:
    """Parâmetros (espelhados em manifest.json, ordem do wizard)."""

    mode: str = "factor"
    factor: float = 2.0
    target_duration_s: float = 15.0
    pitch_compensate: bool = True
    change_duration: bool = True
    fps: float = 25.0
    dry_run: bool = True

    def validate(self) -> None:
        if self.mode not in MODES:
            raise SpeedError(f"mode deve ser um de {MODES}, recebido {self.mode!r}.")
        if self.mode == "factor":
            if (not math.isfinite(self.factor) or self.factor == 0
                    or not SPEED_RANGE[0] <= self.factor <= SPEED_RANGE[1]):
                raise SpeedError(
                    f"factor deve estar em [{SPEED_RANGE[0]:g}, {SPEED_RANGE[1]:g}] "
                    f"sem zero (negativo = reverso), recebido {self.factor!r}."
                )
        else:
            if not math.isfinite(self.target_duration_s) or self.target_duration_s <= 0:
                raise SpeedError(
                    "target_duration_s deve ser > 0 s nos modos por duração, "
                    f"recebido {self.target_duration_s!r}."
                )
        if not math.isfinite(self.fps) or not FPS_RANGE[0] <= self.fps <= FPS_RANGE[1]:
            raise SpeedError(
                f"fps deve estar em [{FPS_RANGE[0]:g}, {FPS_RANGE[1]:g}], "
                f"recebido {self.fps!r}."
            )


def clamp_derived(factor: float) -> tuple[float, bool]:
    lo, hi = DERIVED_FACTOR_RANGE
    clamped = max(lo, min(hi, factor))
    return clamped, clamped != factor


def factors_for(clips: list[dict], params: SpeedParams) -> tuple[list[float], list[str]]:
    """Fator por clip conforme o modo; avisos quando limita o fator."""
    warnings: list[str] = []
    durations_s = [c["duration_frames"] / params.fps for c in clips]
    if params.mode == "factor":
        if params.factor < 0:
            warnings.append(
                "Fator negativo = reverso: áudio pitch_compensate é ignorado "
                "pelo editor em reverso na maioria dos casos."
            )
        return [params.factor] * len(clips), warnings
    if params.mode == "target-duration":
        factors = []
        for clip, dur in zip(clips, durations_s):
            raw = dur / params.target_duration_s
            factor, was_clamped = clamp_derived(raw)
            if was_clamped:
                warnings.append(
                    f"Clip {clip['clip_id']}: fator {raw:.2f}x para caber em "
                    f"{params.target_duration_s:g} s foi limitado a {factor:g}x "
                    f"(faixa segura {DERIVED_FACTOR_RANGE[0]}–{DERIVED_FACTOR_RANGE[1]}x); "
                    "a duração final não será exatamente o alvo."
                )
            factors.append(factor)
        return factors, warnings
    # fit-total
    total_s = sum(durations_s)
    raw = total_s / params.target_duration_s
    factor, was_clamped = clamp_derived(raw)
    if was_clamped:
        warnings.append(
            f"Fator {raw:.2f}x para o total caber em "
            f"{params.target_duration_s:g} s foi limitado a {factor:g}x; "
            "o total final não será exatamente o alvo."
        )
    return [factor] * len(clips), warnings


def validate_clips(clips: list[dict]) -> None:
    if not clips:
        raise SpeedError(
            "Nenhum clip selecionado: escolha ao menos um clip no seletor "
            "nativo (ou passe --clips-json).", 4,
        )
    for clip in clips:
        if not isinstance(clip, dict):
            raise SpeedError(f"Clip inválido na seleção (esperado objeto): {clip!r}", 4)
        if not clip.get("clip_id"):
            raise SpeedError(f"Clip sem clip_id na seleção: {clip!r}", 4)
        dur = clip.get("duration_frames")
        if (isinstance(dur, bool) or not isinstance(dur, (int, float))
                or not math.isfinite(dur) or dur < 1 or int(dur) != dur):
            raise SpeedError(
                f"Clip {clip['clip_id']}: duration_frames deve ser inteiro >= 1, "
                f"recebido {dur!r}.", 4,
            )


WIZARD_STEPS = [
    {"step": "selector", "kind": "native-selector", "parameter": None,
     "label": {"pt-BR": "Escolher clip(s)", "en": "Pick clip(s)"}},
    *[{"step": n, "kind": "parameter", "parameter": n} for n in
      ("mode", "factor", "target_duration_s", "pitch_compensate", "change_duration")],
    {"step": "confirmation", "kind": "confirmation", "parameter": None,
     "label": {"pt-BR": "Confirmar velocidade", "en": "Confirm speed"},
     "shows": ["summary", "warnings", "total_delta_frames", "mcp_calls"]},
]


def confirm_token(plan_core: dict) -> str:
    canonical = json.dumps(plan_core, sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]


def build_plan(clips: list[dict], params: SpeedParams) -> dict:
    params.validate()
    validate_clips(clips)
    factors, warnings = factors_for(clips, params)
    items = []
    for clip, factor in zip(clips, factors):
        old_frames = int(clip["duration_frames"])
        # Reverso mantém a magnitude: duração nova usa |factor|.
        new_frames = max(1, int(round(old_frames / abs(factor)))) \
            if params.change_duration else old_frames
        items.append({
            "clip_id": clip["clip_id"],
            "track_id": clip.get("track_id"),
            "start_frame": clip.get("start_frame"),
            "factor": round(factor, 6),
            "old_duration_frames": old_frames,
            "new_duration_frames": new_frames,
            "old_duration_s": round(old_frames / params.fps, 3),
            "new_duration_s": round(new_frames / params.fps, 3),
            "delta_frames": new_frames - old_frames,
        })
    # Colisão: clip que alonga sobre o próximo da mesma track.
    by_track: dict = {}
    for item in items:
        if item["start_frame"] is not None:
            by_track.setdefault(item["track_id"], []).append(item)
    for track_items in by_track.values():
        ordered = sorted(track_items, key=lambda i: i["start_frame"])
        for current, nxt in zip(ordered, ordered[1:]):
            end = current["start_frame"] + current["new_duration_frames"]
            if end > nxt["start_frame"]:
                warnings.append(
                    f"Clip {current['clip_id']} alonga até o frame {end} e "
                    f"colide com {nxt['clip_id']} (começa em "
                    f"{nxt['start_frame']}): o editor pode recusar ou "
                    "empurrar o vizinho — confira antes de confirmar."
                )
    total_old = sum(i["old_duration_frames"] for i in items)
    total_new = sum(i["new_duration_frames"] for i in items)
    core = {
        "script": SCRIPT_ID,
        "schema_version": PLAN_SCHEMA_VERSION,
        # dry_run fora do token: confirmar o plano nao pode mudar o hash dele.
        "params": {k: v for k, v in asdict(params).items() if k != "dry_run"},
        "items": items,
        "total_old_frames": total_old,
        "total_new_frames": total_new,
        "total_delta_frames": total_new - total_old,
    }
    plan = dict(core)
    plan.update({
        "dry_run": params.dry_run,
        "applied": False,
        "warnings": warnings,
        "summary": (
            f"Velocidade de {len(items)} clip(s) ({params.mode}): "
            f"{total_old / params.fps:.2f} s -> {total_new / params.fps:.2f} s "
            f"({total_new - total_old:+d} frames a {params.fps:g} fps). "
            "Nada muda sem a confirmação final."
        ),
        "wizard": {"steps": WIZARD_STEPS, "current": "confirmation"},
        "mcp_equivalent": {
            "tool": "timeline_batch",
            "arguments": {
                "operations": [
                    {"op": "clip_edit", "clip_id": i["clip_id"],
                     "speed": i["factor"],
                     "pitch_compensate": params.pitch_compensate,
                     "change_duration": params.change_duration}
                    for i in items
                ]
            },
            "note": "Um timeline_batch = um passo de undo para o lote inteiro.",
        },
    })
    plan["confirm_token"] = confirm_token(core)
    return plan


def confirm_plan(plan: dict, token: str | None) -> dict:
    if not token:
        raise SpeedError(
            "Confirmação final ausente: confira o plano e repita com "
            "--confirm <confirm_token do plano>."
        )
    if token != plan["confirm_token"]:
        raise SpeedError(
            "confirm_token não confere com este plano (algo mudou desde o "
            "dry-run?). Gere o plano de novo — nada foi aplicado."
        )
    plan = dict(plan)
    plan["confirmed"] = True
    plan["dry_run"] = False
    return plan


def load_clips(path_arg: str) -> list[dict]:
    try:
        raw = sys.stdin.read() if path_arg == "-" else Path(path_arg).read_text(encoding="utf-8")
        data = json.loads(raw)
    except (OSError, ValueError) as exc:
        raise SpeedError(f"--clips-json ilegível: {exc}", 4) from None
    clips = data.get("clips") if isinstance(data, dict) else data
    if not isinstance(clips, list):
        raise SpeedError("--clips-json deve ser lista de clips ou {clips: [...]}.", 4)
    return clips


def self_test() -> dict:
    checks = []

    def check(name: str, cond: bool) -> None:
        checks.append({"name": name, "ok": bool(cond)})
        if not cond:
            raise SpeedError(f"self-test falhou: {name}", 3)

    clips = [
        {"clip_id": "clip:1", "duration_frames": 250, "start_frame": 0, "track_id": "track:1"},
        {"clip_id": "clip:2", "duration_frames": 125, "start_frame": 250, "track_id": "track:1"},
    ]
    plan = build_plan(clips, SpeedParams(factor=2.0, fps=25.0))
    check("factor halves", [i["new_duration_frames"] for i in plan["items"]] == [125, 62]
          or [i["new_duration_frames"] for i in plan["items"]] == [125, 63])
    check("delta", plan["total_delta_frames"] == plan["total_new_frames"] - 375)
    fit = build_plan(clips, SpeedParams(mode="fit-total", target_duration_s=7.5, fps=25.0))
    check("fit-total 15s->7.5s = 2x", all(i["factor"] == 2.0 for i in fit["items"]))
    tgt = build_plan(clips, SpeedParams(mode="target-duration", target_duration_s=5.0, fps=25.0))
    check("target-duration factors", [i["factor"] for i in tgt["items"]] == [2.0, 1.0])
    slow = build_plan(clips, SpeedParams(factor=0.5, fps=25.0))
    check("collision warned", any("colide" in w for w in slow["warnings"]))
    rev = build_plan(clips, SpeedParams(factor=-2.0, fps=25.0))
    check("reverse warned", any("reverso" in w for w in rev["warnings"]))
    check("mcp batch", plan["mcp_equivalent"]["tool"] == "timeline_batch"
          and len(plan["mcp_equivalent"]["arguments"]["operations"]) == 2)
    check("wizard shape", WIZARD_STEPS[0]["kind"] == "native-selector"
          and WIZARD_STEPS[-1]["kind"] == "confirmation")
    try:
        confirm_plan(plan, "errado")
        check("wrong token refused", False)
    except SpeedError:
        check("wrong token refused", True)
    check("confirm ok", confirm_plan(plan, plan["confirm_token"])["confirmed"] is True)
    try:
        SpeedParams(factor=0).validate()
        check("zero factor rejected", False)
    except SpeedError:
        check("zero factor rejected", True)
    return {"script": SCRIPT_ID, "self_test": "ok", "checks": checks}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Velocidade dos clips (plano + confirmação).")
    ap.add_argument("--clips-json", help="seleção do seletor nativo (arquivo ou - p/ stdin)")
    ap.add_argument("--mode", choices=MODES, default=SpeedParams.mode)
    ap.add_argument("--factor", type=float, default=SpeedParams.factor)
    ap.add_argument("--target-duration-s", type=float, default=SpeedParams.target_duration_s)
    ap.add_argument("--pitch-compensate", action=argparse.BooleanOptionalAction,
                    default=SpeedParams.pitch_compensate)
    ap.add_argument("--change-duration", action=argparse.BooleanOptionalAction,
                    default=SpeedParams.change_duration)
    ap.add_argument("--fps", type=float, default=SpeedParams.fps)
    ap.add_argument("--wizard", action="store_true")
    ap.add_argument("--confirm", help="confirm_token do plano aprovado")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)
    try:
        if args.self_test:
            print(json.dumps(self_test(), ensure_ascii=False, indent=2))
            return 0
        if args.wizard:
            print(json.dumps({"script": SCRIPT_ID, "steps": WIZARD_STEPS},
                             ensure_ascii=False, indent=2))
            return 0
        if not args.clips_json:
            raise SpeedError(
                "Informe a seleção do seletor nativo com --clips-json "
                "(ou --wizard/--self-test).", 4,
            )
        params = SpeedParams(
            mode=args.mode, factor=args.factor,
            target_duration_s=args.target_duration_s,
            pitch_compensate=args.pitch_compensate,
            change_duration=args.change_duration, fps=args.fps,
            dry_run=args.confirm is None,
        )
        plan = build_plan(load_clips(args.clips_json), params)
        if args.confirm is not None:
            plan = confirm_plan(plan, args.confirm)
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0
    except SpeedError as exc:
        print(json.dumps({"error": str(exc), "script": SCRIPT_ID},
                         ensure_ascii=False), file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    raise SystemExit(main())
