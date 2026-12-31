#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Fades em lote (Fase 22, utilitários 2).

Applet Python sem IA: aplica fade in/out de áudio e/ou vídeo em vários
clips de uma vez, com as regras que evitam o lote quebrar no meio:

* clip mais curto que ``skip_shorter_than_s`` é **pulado** (com motivo
  no plano), porque o fade comeria o clip inteiro;
* fade in + out maior que o clip é **reduzido proporcionalmente** e
  avisado, nunca estoura a duração (o ``audio_edit set_fade`` recusa
  fade maior que o clip);
* ``only_edges``: fade in só no primeiro clip e out só no último
  (abertura/fechamento), em vez de fade em cada corte.

Fluxo dos applets da Fase 22: **seletor nativo** entrega os clips
(``--clips-json``), **parâmetros um por vez** (``--wizard``),
**confirmação final** com ``confirm_token``. O script não edita a
timeline: o plano traz os frames finais por clip e as chamadas prontas
— ``audio_edit set_fade`` (áudio) e ``effect_edit add
fade_from_black``/``fade_to_black`` (vídeo) — para o runner/MCP aplicar
num passo de undo após a confirmação. Fade 0 remove o fade existente.

Uso::

    python3 script.py --clips-json selecao.json --fade-in-s 0.5 --fade-out-s 0.5
    python3 script.py --clips-json selecao.json --only-edges --fade-in-s 1 --fade-out-s 2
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

SCRIPT_ID = "batch-fades"
PLAN_SCHEMA_VERSION = 1

APPLY_TO = ("audio", "video", "both")
FADE_RANGE = (0.0, 30.0)
FPS_RANGE = (1.0, 240.0)


class FadesError(Exception):
    """Erro acionável. exit_code: 2 parâmetro, 4 entrada/seleção."""

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


@dataclass
class FadesParams:
    """Parâmetros (espelhados em manifest.json, ordem do wizard)."""

    fade_in_s: float = 0.5
    fade_out_s: float = 0.5
    apply_to: str = "both"
    skip_shorter_than_s: float = 1.0
    only_edges: bool = False
    fps: float = 25.0
    dry_run: bool = True

    def validate(self) -> None:
        for name in ("fade_in_s", "fade_out_s"):
            value = getattr(self, name)
            if not math.isfinite(value) or not FADE_RANGE[0] <= value <= FADE_RANGE[1]:
                raise FadesError(
                    f"{name} deve estar em [{FADE_RANGE[0]:g}, {FADE_RANGE[1]:g}] s, "
                    f"recebido {value!r}."
                )
        if self.fade_in_s == 0 and self.fade_out_s == 0:
            raise FadesError(
                "fade_in_s e fade_out_s estão os dois em 0: isso removeria "
                "todos os fades da seleção. Se é isso mesmo, confirme com "
                "um dos dois > 0 e o outro 0 removendo só aquele lado — ou "
                "ajuste os valores."
            )
        if self.apply_to not in APPLY_TO:
            raise FadesError(
                f"apply_to deve ser um de {APPLY_TO}, recebido {self.apply_to!r}."
            )
        if not math.isfinite(self.skip_shorter_than_s) or self.skip_shorter_than_s < 0:
            raise FadesError(
                f"skip_shorter_than_s deve ser >= 0 s, recebido {self.skip_shorter_than_s!r}."
            )
        if not math.isfinite(self.fps) or not FPS_RANGE[0] <= self.fps <= FPS_RANGE[1]:
            raise FadesError(
                f"fps deve estar em [{FPS_RANGE[0]:g}, {FPS_RANGE[1]:g}], "
                f"recebido {self.fps!r}."
            )


def validate_clips(clips: list[dict]) -> None:
    if not clips:
        raise FadesError(
            "Nenhum clip selecionado: escolha ao menos um clip no seletor "
            "nativo (ou passe --clips-json).", 4,
        )
    for clip in clips:
        if not isinstance(clip, dict):
            raise FadesError(f"Clip inválido na seleção (esperado objeto): {clip!r}", 4)
        if not clip.get("clip_id"):
            raise FadesError(f"Clip sem clip_id na seleção: {clip!r}", 4)
        dur = clip.get("duration_frames")
        if (isinstance(dur, bool) or not isinstance(dur, (int, float))
                or not math.isfinite(dur) or dur < 1 or int(dur) != dur):
            raise FadesError(
                f"Clip {clip['clip_id']}: duration_frames deve ser inteiro >= 1, "
                f"recebido {dur!r}.", 4,
            )


def fade_frames_for(duration_frames: int, want_in: int, want_out: int) -> tuple[int, int, bool]:
    """(in, out, reduzido?) — in+out nunca passa da duração do clip."""
    total = want_in + want_out
    if total <= duration_frames:
        return want_in, want_out, False
    scale = duration_frames / total
    fade_in = int(math.floor(want_in * scale))
    fade_out = duration_frames - fade_in
    return fade_in, fade_out, True


WIZARD_STEPS = [
    {"step": "selector", "kind": "native-selector", "parameter": None,
     "label": {"pt-BR": "Escolher clip(s)", "en": "Pick clip(s)"}},
    *[{"step": n, "kind": "parameter", "parameter": n} for n in
      ("fade_in_s", "fade_out_s", "apply_to", "skip_shorter_than_s", "only_edges")],
    {"step": "confirmation", "kind": "confirmation", "parameter": None,
     "label": {"pt-BR": "Confirmar fades", "en": "Confirm fades"},
     "shows": ["summary", "warnings", "skipped", "mcp_calls"]},
]


def confirm_token(plan_core: dict) -> str:
    canonical = json.dumps(plan_core, sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]


def build_plan(clips: list[dict], params: FadesParams) -> dict:
    params.validate()
    validate_clips(clips)
    want_in = int(round(params.fade_in_s * params.fps))
    want_out = int(round(params.fade_out_s * params.fps))
    skip_frames = params.skip_shorter_than_s * params.fps

    # Ordem por posição define primeiro/último no only_edges; clips sem
    # start_frame mantêm a ordem da seleção.
    ordered = sorted(
        enumerate(clips),
        key=lambda pair: (pair[1].get("start_frame") is None,
                          pair[1].get("start_frame") or 0, pair[0]),
    )
    first_id = ordered[0][1]["clip_id"]
    last_id = ordered[-1][1]["clip_id"]

    items, skipped, warnings = [], [], []
    for clip in clips:
        duration = int(clip["duration_frames"])
        if duration < skip_frames:
            skipped.append({
                "clip_id": clip["clip_id"],
                "duration_frames": duration,
                "reason": (
                    f"clip de {duration / params.fps:.2f} s < "
                    f"skip_shorter_than_s ({params.skip_shorter_than_s:g} s)"
                ),
            })
            continue
        clip_in = want_in if (not params.only_edges or clip["clip_id"] == first_id) else 0
        clip_out = want_out if (not params.only_edges or clip["clip_id"] == last_id) else 0
        fade_in, fade_out, reduced = fade_frames_for(duration, clip_in, clip_out)
        if reduced:
            warnings.append(
                f"Clip {clip['clip_id']}: fade in+out ({clip_in}+{clip_out} "
                f"frames) maior que o clip ({duration}); reduzido para "
                f"{fade_in}+{fade_out} proporcionalmente."
            )
        items.append({
            "clip_id": clip["clip_id"],
            "duration_frames": duration,
            "fade_in_frames": fade_in,
            "fade_out_frames": fade_out,
            "fade_in_s": round(fade_in / params.fps, 3),
            "fade_out_s": round(fade_out / params.fps, 3),
            "reduced": reduced,
        })
    if skipped:
        warnings.append(
            f"{len(skipped)} clip(s) curto(s) pulado(s) — veja 'skipped' no plano."
        )
    if not items:
        warnings.append(
            "Nenhum clip receberia fade (todos pulados): reduza "
            "skip_shorter_than_s ou selecione clips mais longos."
        )

    calls = []
    for item in items:
        if params.apply_to in ("audio", "both"):
            calls.append({
                "tool": "audio_edit", "action": "set_fade",
                "arguments": {"clip_id": item["clip_id"],
                              "fade_in_frames": item["fade_in_frames"],
                              "fade_out_frames": item["fade_out_frames"]},
            })
        if params.apply_to in ("video", "both"):
            if item["fade_in_frames"] > 0:
                calls.append({
                    "tool": "effect_edit", "action": "add",
                    "arguments": {"clip_id": item["clip_id"],
                                  "effect_id": "fade_from_black",
                                  "params": {"out": item["fade_in_frames"]}},
                })
            if item["fade_out_frames"] > 0:
                calls.append({
                    "tool": "effect_edit", "action": "add",
                    "arguments": {"clip_id": item["clip_id"],
                                  "effect_id": "fade_to_black",
                                  "params": {"in": -item["fade_out_frames"]}},
                })

    core = {
        "script": SCRIPT_ID,
        "schema_version": PLAN_SCHEMA_VERSION,
        # dry_run fora do token: confirmar o plano nao pode mudar o hash dele.
        "params": {k: v for k, v in asdict(params).items() if k != "dry_run"},
        "items": items,
        "skipped": skipped,
    }
    plan = dict(core)
    plan.update({
        "dry_run": params.dry_run,
        "applied": False,
        "warnings": warnings,
        "summary": (
            f"Fades em {len(items)} clip(s) ({params.apply_to}"
            f"{', só bordas' if params.only_edges else ''}): in "
            f"{params.fade_in_s:g} s, out {params.fade_out_s:g} s a "
            f"{params.fps:g} fps; {len(skipped)} pulado(s). "
            "Nada muda sem a confirmação final."
        ),
        "wizard": {"steps": WIZARD_STEPS, "current": "confirmation"},
        "mcp_equivalent": {
            "calls": calls,
            "note": (
                "Runner aplica as chamadas num passo de undo; fade de vídeo "
                "0 não gera chamada (remover efeito existente é effect_edit "
                "remove, fora deste lote)."
            ),
        },
    })
    plan["confirm_token"] = confirm_token(core)
    return plan


def confirm_plan(plan: dict, token: str | None) -> dict:
    if not token:
        raise FadesError(
            "Confirmação final ausente: confira o plano e repita com "
            "--confirm <confirm_token do plano>."
        )
    if token != plan["confirm_token"]:
        raise FadesError(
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
        raise FadesError(f"--clips-json ilegível: {exc}", 4) from None
    clips = data.get("clips") if isinstance(data, dict) else data
    if not isinstance(clips, list):
        raise FadesError("--clips-json deve ser lista de clips ou {clips: [...]}.", 4)
    return clips


def self_test() -> dict:
    checks = []

    def check(name: str, cond: bool) -> None:
        checks.append({"name": name, "ok": bool(cond)})
        if not cond:
            raise FadesError(f"self-test falhou: {name}", 3)

    clips = [
        {"clip_id": "clip:1", "duration_frames": 250, "start_frame": 0},
        {"clip_id": "clip:2", "duration_frames": 10, "start_frame": 250},
        {"clip_id": "clip:3", "duration_frames": 30, "start_frame": 260},
    ]
    plan = build_plan(clips, FadesParams(fade_in_s=1.0, fade_out_s=1.0,
                                         skip_shorter_than_s=0.5, fps=25.0))
    check("short skipped", [s["clip_id"] for s in plan["skipped"]] == ["clip:2"])
    by_id = {i["clip_id"]: i for i in plan["items"]}
    check("normal fade frames", by_id["clip:1"]["fade_in_frames"] == 25)
    check("reduced fits clip", by_id["clip:3"]["reduced"] is True
          and by_id["clip:3"]["fade_in_frames"] + by_id["clip:3"]["fade_out_frames"] == 30)
    edges = build_plan(clips, FadesParams(only_edges=True, skip_shorter_than_s=0, fps=25.0))
    e = {i["clip_id"]: i for i in edges["items"]}
    check("only edges", e["clip:1"]["fade_out_frames"] == 0
          and e["clip:3"]["fade_in_frames"] == 0
          and e["clip:2"]["fade_in_frames"] == 0 and e["clip:2"]["fade_out_frames"] == 0)
    check("mcp calls both", any(c["tool"] == "audio_edit" for c in plan["mcp_equivalent"]["calls"])
          and any(c["tool"] == "effect_edit" for c in plan["mcp_equivalent"]["calls"]))
    audio_only = build_plan(clips, FadesParams(apply_to="audio", fps=25.0))
    check("audio only calls",
          all(c["tool"] == "audio_edit" for c in audio_only["mcp_equivalent"]["calls"]))
    check("wizard shape", WIZARD_STEPS[0]["kind"] == "native-selector"
          and WIZARD_STEPS[-1]["kind"] == "confirmation")
    try:
        confirm_plan(plan, "errado")
        check("wrong token refused", False)
    except FadesError:
        check("wrong token refused", True)
    check("confirm ok", confirm_plan(plan, plan["confirm_token"])["confirmed"] is True)
    try:
        FadesParams(fade_in_s=0, fade_out_s=0).validate()
        check("both zero rejected", False)
    except FadesError:
        check("both zero rejected", True)
    return {"script": SCRIPT_ID, "self_test": "ok", "checks": checks}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Fades em lote (plano + confirmação).")
    ap.add_argument("--clips-json", help="seleção do seletor nativo (arquivo ou - p/ stdin)")
    ap.add_argument("--fade-in-s", type=float, default=FadesParams.fade_in_s)
    ap.add_argument("--fade-out-s", type=float, default=FadesParams.fade_out_s)
    ap.add_argument("--apply-to", choices=APPLY_TO, default=FadesParams.apply_to)
    ap.add_argument("--skip-shorter-than-s", type=float,
                    default=FadesParams.skip_shorter_than_s)
    ap.add_argument("--only-edges", action="store_true")
    ap.add_argument("--fps", type=float, default=FadesParams.fps)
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
            raise FadesError(
                "Informe a seleção do seletor nativo com --clips-json "
                "(ou --wizard/--self-test).", 4,
            )
        params = FadesParams(
            fade_in_s=args.fade_in_s, fade_out_s=args.fade_out_s,
            apply_to=args.apply_to, skip_shorter_than_s=args.skip_shorter_than_s,
            only_edges=args.only_edges, fps=args.fps,
            dry_run=args.confirm is None,
        )
        plan = build_plan(load_clips(args.clips_json), params)
        if args.confirm is not None:
            plan = confirm_plan(plan, args.confirm)
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0
    except FadesError as exc:
        print(json.dumps({"error": str(exc), "script": SCRIPT_ID},
                         ensure_ascii=False), file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    raise SystemExit(main())
