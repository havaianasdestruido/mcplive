#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Redimensionar / reframe 16:9 · 9:16 · 1:1 (Fase 22, utilitários 2).

Applet Python sem IA (nada de detecção de rosto — isso é o reframe-face
da Fase 18): reenquadra para a proporção alvo com matemática pura.

Modos:
* ``crop``      corta as bordas para preencher; foco manual (focus_x/y
                0..1) ancora o corte onde o sujeito está.
* ``pad``       mantém o quadro inteiro com barras (pad_color).
* ``blur-pad``  barras preenchidas com o próprio vídeo ampliado e
                desfocado (o visual clássico de vertical reaproveitado).

Fluxo dos applets da Fase 22: **seletor nativo** entrega os clips
(``--clips-json``) ou um arquivo (``--input``), **parâmetros um por vez**
(``--wizard`` lista a ordem), **confirmação final** com ``confirm_token``
do plano. O script não edita a timeline: o plano traz, por clip, o
``crop_rect``, o tamanho de saída, o transform pronto para
``effect_edit set_transform`` e o filtro ffmpeg equivalente; quem aplica
é o runner/MCP num passo de undo, depois da confirmação.

Uso::

    python3 script.py --clips-json selecao.json --target-aspect 9:16
    python3 script.py --input video.mp4 --target-aspect 1:1 --mode blur-pad
    python3 script.py --source-width 1920 --source-height 1080 --target-aspect 9:16
    python3 script.py --wizard
    python3 script.py --self-test

Só biblioteca padrão; ffprobe só para ler dimensões de ``--input``
quando --source-width/--source-height não são passados.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import re
import shutil
import subprocess
import sys
from dataclasses import asdict, dataclass
from pathlib import Path

SCRIPT_ID = "reframe-aspect"
PLAN_SCHEMA_VERSION = 1

ASPECTS = {"16:9": (16, 9), "9:16": (9, 16), "1:1": (1, 1)}
MODES = ("crop", "pad", "blur-pad")
OUTPUT_HEIGHT_RANGE = (144, 4320)
_HEX_COLOR_RE = re.compile(r"^#[0-9A-Fa-f]{6}$")


class ReframeError(Exception):
    """Erro acionável. exit_code: 2 parâmetro, 3 ffprobe, 4 entrada."""

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


@dataclass
class ReframeParams:
    """Parâmetros (espelhados em manifest.json, ordem do wizard)."""

    target_aspect: str = "9:16"
    mode: str = "crop"
    output_height: int = 1920
    focus_x: float = 0.5
    focus_y: float = 0.5
    pad_color: str = "#000000"
    dry_run: bool = True

    def validate(self) -> None:
        if self.target_aspect not in ASPECTS:
            raise ReframeError(
                f"target_aspect deve ser um de {tuple(ASPECTS)}, "
                f"recebido {self.target_aspect!r}."
            )
        if self.mode not in MODES:
            raise ReframeError(f"mode deve ser um de {MODES}, recebido {self.mode!r}.")
        if not OUTPUT_HEIGHT_RANGE[0] <= self.output_height <= OUTPUT_HEIGHT_RANGE[1]:
            raise ReframeError(
                f"output_height deve estar em [{OUTPUT_HEIGHT_RANGE[0]}, "
                f"{OUTPUT_HEIGHT_RANGE[1]}] px, recebido {self.output_height!r}."
            )
        for name in ("focus_x", "focus_y"):
            value = getattr(self, name)
            if not math.isfinite(value) or not 0.0 <= value <= 1.0:
                raise ReframeError(
                    f"{name} deve estar em [0, 1] (0=início, 0.5=centro, "
                    f"1=fim), recebido {value!r}."
                )
        if not _HEX_COLOR_RE.match(self.pad_color or ""):
            raise ReframeError(
                f"pad_color deve ser #RRGGBB, recebido {self.pad_color!r}."
            )


def even(value: float) -> int:
    """Arredonda para inteiro par >= 2 (exigência de codec yuv420)."""
    return max(2, int(round(value / 2.0)) * 2)


def output_size(params: ReframeParams) -> tuple[int, int]:
    aw, ah = ASPECTS[params.target_aspect]
    height = even(params.output_height)
    width = even(height * aw / ah)
    return width, height


def crop_rect(src_w: int, src_h: int, params: ReframeParams) -> dict:
    """Maior retângulo da proporção alvo dentro da fonte, ancorado no foco."""
    aw, ah = ASPECTS[params.target_aspect]
    target = aw / ah
    if src_w / src_h > target:  # fonte mais larga: corta laterais
        crop_h = src_h
        crop_w = even(src_h * target)
    else:  # fonte mais alta/igual: corta topo/base
        crop_w = src_w
        crop_h = even(src_w / target)
    crop_w = min(crop_w, src_w)
    crop_h = min(crop_h, src_h)
    x = int(round((src_w - crop_w) * params.focus_x))
    y = int(round((src_h - crop_h) * params.focus_y))
    x = max(0, min(x, src_w - crop_w))
    y = max(0, min(y, src_h - crop_h))
    return {"x": x, "y": y, "width": crop_w, "height": crop_h}


def fit_rect(src_w: int, src_h: int, out_w: int, out_h: int) -> dict:
    """Retângulo da fonte inteira cabendo na saída (pad/blur-pad)."""
    scale = min(out_w / src_w, out_h / src_h)
    width, height = even(src_w * scale), even(src_h * scale)
    return {
        "x": (out_w - width) // 2,
        "y": (out_h - height) // 2,
        "width": width,
        "height": height,
        "scale": round(scale, 6),
    }


def ffmpeg_filter(item: dict, params: ReframeParams) -> str:
    out_w, out_h = item["output_size"]["width"], item["output_size"]["height"]
    if params.mode == "crop":
        r = item["crop_rect"]
        return (
            f"crop={r['width']}:{r['height']}:{r['x']}:{r['y']},"
            f"scale={out_w}:{out_h}"
        )
    if params.mode == "pad":
        color = "0x" + params.pad_color[1:]
        return (
            f"scale={out_w}:{out_h}:force_original_aspect_ratio=decrease,"
            f"pad={out_w}:{out_h}:(ow-iw)/2:(oh-ih)/2:color={color}"
        )
    # blur-pad: fundo ampliado+desfocado, frente inteira por cima
    return (
        f"split[a][b];"
        f"[a]scale={out_w}:{out_h}:force_original_aspect_ratio=increase,"
        f"crop={out_w}:{out_h},gblur=sigma=40[bg];"
        f"[b]scale={out_w}:{out_h}:force_original_aspect_ratio=decrease[fg];"
        f"[bg][fg]overlay=(W-w)/2:(H-h)/2"
    )


def plan_item(clip: dict, params: ReframeParams) -> dict:
    if not isinstance(clip, dict):
        raise ReframeError(f"Clip inválido na seleção (esperado objeto): {clip!r}", 4)
    raw_w, raw_h = clip.get("width"), clip.get("height")
    if any(isinstance(v, bool) or not isinstance(v, (int, float))
           or not math.isfinite(v) or int(v) != v for v in (raw_w, raw_h)):
        raise ReframeError(
            f"Clip {clip.get('clip_id', '?')}: width/height devem ser inteiros > 0, "
            f"recebido {raw_w!r}x{raw_h!r}.", 4)
    src_w, src_h = int(raw_w), int(raw_h)
    if src_w <= 0 or src_h <= 0:
        raise ReframeError(
            f"Clip {clip.get('clip_id', '?')}: width/height devem ser > 0, "
            f"recebido {src_w}x{src_h}.", 4,
        )
    out_w, out_h = output_size(params)
    rect = crop_rect(src_w, src_h, params)
    fit = fit_rect(src_w, src_h, out_w, out_h)
    # Transform para effect_edit set_transform: no crop, o clip é ampliado
    # até a área cortada preencher a saída e deslocado pelo foco; no pad,
    # o clip inteiro é encaixado (fit). blur-pad precisa de duas camadas:
    # o plano marca isso e o runner duplica o clip (fundo desfocado).
    if params.mode == "crop":
        scale = out_w / rect["width"]
        transform = {
            "x": round(-rect["x"] * scale, 2),
            "y": round(-rect["y"] * scale, 2),
            "width": round(src_w * scale, 2),
            "height": round(src_h * scale, 2),
            "opacity": 1,
            "rotation": 0,
        }
    else:
        transform = {
            "x": fit["x"], "y": fit["y"],
            "width": fit["width"], "height": fit["height"],
            "opacity": 1, "rotation": 0,
        }
    item = {
        "clip_id": clip.get("clip_id"),
        "source_size": {"width": src_w, "height": src_h},
        "output_size": {"width": out_w, "height": out_h},
        "crop_rect": rect if params.mode == "crop" else None,
        "fit_rect": fit if params.mode != "crop" else None,
        "transform": transform,
        "needs_background_layer": params.mode == "blur-pad",
        "upscale": round(max(out_w / (rect["width"] if params.mode == "crop" else src_w),
                             out_h / (rect["height"] if params.mode == "crop" else src_h)), 3),
    }
    item["ffmpeg_filter"] = ffmpeg_filter(item, params)
    return item


WIZARD_STEPS = [
    {"step": "selector", "kind": "native-selector", "parameter": None,
     "label": {"pt-BR": "Escolher clip(s)", "en": "Pick clip(s)"}},
    *[{"step": n, "kind": "parameter", "parameter": n} for n in
      ("target_aspect", "mode", "output_height", "focus_x", "focus_y", "pad_color")],
    {"step": "confirmation", "kind": "confirmation", "parameter": None,
     "label": {"pt-BR": "Confirmar reframe", "en": "Confirm reframe"},
     "shows": ["summary", "warnings", "crop_rect", "output_size", "mcp_calls"]},
]


def confirm_token(plan_core: dict) -> str:
    canonical = json.dumps(plan_core, sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]


def build_plan(clips: list[dict], params: ReframeParams) -> dict:
    params.validate()
    if not clips:
        raise ReframeError(
            "Nenhum clip selecionado: escolha ao menos um clip no seletor "
            "nativo (ou passe --clips-json/--input/--source-width+--source-height).",
            4,
        )
    items = [plan_item(c, params) for c in clips]
    warnings = []
    for item in items:
        if item["upscale"] > 1.5:
            warnings.append(
                f"Clip {item['clip_id']}: upscale de {item['upscale']}x para "
                f"{item['output_size']['width']}x{item['output_size']['height']} "
                "— pode borrar; considere output_height menor."
            )
        if params.mode == "crop":
            src, rect = item["source_size"], item["crop_rect"]
            lost = 1 - (rect["width"] * rect["height"]) / (src["width"] * src["height"])
            if lost > 0.5:
                warnings.append(
                    f"Clip {item['clip_id']}: crop descarta {lost:.0%} do quadro; "
                    "pad/blur-pad mantém tudo, se o sujeito estiver nas bordas."
                )
    if params.mode == "blur-pad":
        warnings.append(
            "blur-pad precisa de camada de fundo duplicada e desfocada; o "
            "runner cria a cópia — confira o resultado antes de renderizar."
        )
    out = items[0]["output_size"]
    core = {
        "script": SCRIPT_ID,
        "schema_version": PLAN_SCHEMA_VERSION,
        # dry_run fora do token: confirmar o plano nao pode mudar o hash dele.
        "params": {k: v for k, v in asdict(params).items() if k != "dry_run"},
        "items": items,
    }
    plan = dict(core)
    plan.update(
        {
            "dry_run": params.dry_run,
            "applied": False,
            "warnings": warnings,
            "summary": (
                f"Reframe de {len(items)} clip(s) para {params.target_aspect} "
                f"({out['width']}x{out['height']}) em modo {params.mode}"
                + (f", foco ({params.focus_x:g}, {params.focus_y:g})"
                   if params.mode == "crop" else "")
                + ". Nada muda sem a confirmação final."
            ),
            "wizard": {"steps": WIZARD_STEPS, "current": "confirmation"},
            "mcp_equivalent": {
                "calls": [
                    {"tool": "effect_edit", "action": "set_transform",
                     "arguments": {"clip_id": i["clip_id"], **i["transform"]}}
                    for i in items if i["clip_id"]
                ],
                "note": (
                    "Aplicar = effect_edit set_transform por clip (um undo no "
                    "runner) + perfil de sequência na proporção alvo; "
                    "blur-pad ainda duplica o clip como fundo desfocado."
                ),
            },
        }
    )
    plan["confirm_token"] = confirm_token(core)
    return plan


def confirm_plan(plan: dict, token: str | None) -> dict:
    """Confirmação final: marca o plano como confirmado p/ o runner aplicar."""
    if not token:
        raise ReframeError(
            "Confirmação final ausente: confira o plano e repita com "
            "--confirm <confirm_token do plano>."
        )
    if token != plan["confirm_token"]:
        raise ReframeError(
            "confirm_token não confere com este plano (algo mudou desde o "
            "dry-run?). Gere o plano de novo — nada foi aplicado."
        )
    plan = dict(plan)
    plan["confirmed"] = True
    plan["dry_run"] = False
    return plan


# ------------------------------------------------------------- entrada/CLI


def probe_size(path: Path) -> tuple[int, int]:
    if not path.is_file():
        raise ReframeError(f"Arquivo não encontrado: {path}", 4)
    if shutil.which("ffprobe") is None:
        raise ReframeError(
            "ffprobe não encontrado para ler as dimensões; passe "
            "--source-width e --source-height.", 3,
        )
    proc = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "v:0",
         "-show_entries", "stream=width,height", "-of", "json", str(path)],
        capture_output=True, text=True,
    )
    try:
        stream = json.loads(proc.stdout)["streams"][0]
        return int(stream["width"]), int(stream["height"])
    except (ValueError, KeyError, IndexError):
        raise ReframeError(
            f"Não consegui ler dimensões de vídeo de {path.name} com ffprobe; "
            "passe --source-width/--source-height.", 4,
        ) from None


def load_clips(args: argparse.Namespace) -> list[dict]:
    if args.clips_json:
        try:
            raw = Path(args.clips_json).read_text(encoding="utf-8") \
                if args.clips_json != "-" else sys.stdin.read()
            data = json.loads(raw)
        except (OSError, ValueError) as exc:
            raise ReframeError(f"--clips-json ilegível: {exc}", 4) from None
        clips = data.get("clips") if isinstance(data, dict) else data
        if not isinstance(clips, list):
            raise ReframeError("--clips-json deve ser lista de clips ou {clips: [...]}.", 4)
        return clips
    if args.input:
        width, height = (args.source_width, args.source_height) \
            if args.source_width and args.source_height else probe_size(Path(args.input))
        return [{"clip_id": None, "width": width, "height": height}]
    if args.source_width and args.source_height:
        return [{"clip_id": None, "width": args.source_width, "height": args.source_height}]
    raise ReframeError(
        "Informe a seleção: --clips-json (seletor nativo), --input arquivo "
        "ou --source-width/--source-height.", 4,
    )


def self_test() -> dict:
    checks = []

    def check(name: str, cond: bool) -> None:
        checks.append({"name": name, "ok": bool(cond)})
        if not cond:
            raise ReframeError(f"self-test falhou: {name}", 3)

    p = ReframeParams(target_aspect="9:16", output_height=1920)
    check("9:16 size", output_size(p) == (1080, 1920))
    check("16:9 size", output_size(ReframeParams("16:9", output_height=1080)) == (1920, 1080))
    check("1:1 size", output_size(ReframeParams("1:1", output_height=1080)) == (1080, 1080))
    rect = crop_rect(1920, 1080, p)
    check("crop 16:9->9:16", rect == {"x": 656, "y": 0, "width": 608, "height": 1080})
    left = crop_rect(1920, 1080, ReframeParams(focus_x=0.0))
    right = crop_rect(1920, 1080, ReframeParams(focus_x=1.0))
    check("focus anchors", left["x"] == 0 and right["x"] == 1920 - right["width"])
    plan = build_plan(
        [{"clip_id": "clip:1", "width": 1920, "height": 1080},
         {"clip_id": "clip:2", "width": 720, "height": 1280}],
        ReframeParams(mode="blur-pad"),
    )
    check("blur-pad filter", "gblur" in plan["items"][0]["ffmpeg_filter"]
          and plan["items"][0]["needs_background_layer"] is True)
    check("mcp calls", len(plan["mcp_equivalent"]["calls"]) == 2)
    check("wizard shape", WIZARD_STEPS[0]["kind"] == "native-selector"
          and WIZARD_STEPS[-1]["kind"] == "confirmation"
          and all(s["parameter"] for s in WIZARD_STEPS[1:-1]))
    try:
        confirm_plan(plan, "errado")
        check("wrong token refused", False)
    except ReframeError:
        check("wrong token refused", True)
    check("confirm ok", confirm_plan(plan, plan["confirm_token"])["confirmed"] is True)
    try:
        ReframeParams(focus_x=1.5).validate()
        check("bad focus rejected", False)
    except ReframeError:
        check("bad focus rejected", True)
    return {"script": SCRIPT_ID, "self_test": "ok", "checks": checks}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Reframe 16:9/9:16/1:1 (plano + confirmação).")
    ap.add_argument("--clips-json", help="seleção do seletor nativo (arquivo ou - p/ stdin)")
    ap.add_argument("--input", help="arquivo de mídia (dimensões via ffprobe)")
    ap.add_argument("--source-width", type=int)
    ap.add_argument("--source-height", type=int)
    ap.add_argument("--target-aspect", choices=tuple(ASPECTS), default=ReframeParams.target_aspect)
    ap.add_argument("--mode", choices=MODES, default=ReframeParams.mode)
    ap.add_argument("--output-height", type=int, default=ReframeParams.output_height)
    ap.add_argument("--focus-x", type=float, default=ReframeParams.focus_x)
    ap.add_argument("--focus-y", type=float, default=ReframeParams.focus_y)
    ap.add_argument("--pad-color", default=ReframeParams.pad_color)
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
        params = ReframeParams(
            target_aspect=args.target_aspect, mode=args.mode,
            output_height=args.output_height, focus_x=args.focus_x,
            focus_y=args.focus_y, pad_color=args.pad_color,
            dry_run=args.confirm is None,
        )
        plan = build_plan(load_clips(args), params)
        if args.confirm is not None:
            plan = confirm_plan(plan, args.confirm)
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0
    except ReframeError as exc:
        print(json.dumps({"error": str(exc), "script": SCRIPT_ID},
                         ensure_ascii=False), file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    raise SystemExit(main())
