#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Legenda burn-in — queimar legenda no vídeo (Fase 22, utilitários 2).

Applet Python sem IA: pega um vídeo + arquivo de legenda (.srt/.ass/.vtt)
e monta o plano de burn-in com o filtro ``subtitles`` do ffmpeg (libass),
com estilo configurável (fonte, tamanho, cores, contorno, caixa, posição).
Nada de transcrição/modelo: a legenda já existe, o applet só a grava nos
pixels — útil para Reels/Shorts/TikTok, onde legenda embutida como faixa
some ou é ignorada pela plataforma.

Fluxo (o mesmo dos outros applets da Fase 22):
1. **Seletor nativo** — o host (GUI/MCP) entrega o alvo escolhido no
   seletor nativo do editor (clip selecionado, clip do bin ou arquivo);
   na CLI é ``--input`` + ``--subtitles``.
2. **Parâmetros um por vez** — ``--wizard`` lista os passos na ordem em
   que a interface pergunta (um parâmetro por tela); o manifesto declara
   a mesma ordem.
3. **Confirmação final** — o plano (dry-run, padrão) traz resumo, avisos
   e ``confirm_token`` (hash do plano). Só com ``--apply --confirm
   <token>`` o ffmpeg roda de verdade; token errado/ausente = recusa,
   nada é gravado. O arquivo de entrada nunca é sobrescrito.

Uso::

    python3 script.py video.mp4 --subtitles legenda.srt          # plano
    python3 script.py video.mp4 --subtitles legenda.srt \
        --font-size 28 --position bottom --box \
        --apply --confirm <token-do-plano>                       # queima
    python3 script.py --wizard                                   # passos
    python3 script.py --self-test                                # sintético

Só biblioteca padrão; a queima é do ffmpeg com libass (filtro
``subtitles``). Sem ffmpeg o plano ainda sai, com aviso — nunca um
comando inventado sem avisar que não dá para executar aqui.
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
import tempfile
from dataclasses import asdict, dataclass
from pathlib import Path

SCRIPT_ID = "burn-in-subtitles"
PLAN_SCHEMA_VERSION = 1

POSITIONS = ("bottom", "top", "center")
# Alinhamento ASS (numpad): 2=baixo-centro, 8=topo-centro, 5=centro.
ASS_ALIGNMENT = {"bottom": 2, "top": 8, "center": 5}
SUBTITLE_EXTS = (".srt", ".ass", ".ssa", ".vtt")
FONT_SIZE_RANGE = (8.0, 120.0)
OUTLINE_RANGE = (0.0, 10.0)
MARGIN_V_RANGE = (0, 400)

_HEX_COLOR_RE = re.compile(r"^#[0-9A-Fa-f]{6}$")
_SRT_TIME_RE = re.compile(
    r"(\d{2}):(\d{2}):(\d{2})[,.](\d{3})\s*-->\s*(\d{2}):(\d{2}):(\d{2})[,.](\d{3})"
)


class BurnInError(Exception):
    """Erro acionável. exit_code: 2 parâmetro, 3 ffmpeg, 4 entrada."""

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


@dataclass
class BurnInParams:
    """Parâmetros configuráveis (espelhados em manifest.json, na ordem
    em que o wizard pergunta — um por vez)."""

    font_name: str = "DejaVu Sans"
    font_size: float = 24.0
    primary_color: str = "#FFFFFF"
    outline_color: str = "#000000"
    outline_width: float = 2.0
    bold: bool = False
    box: bool = False
    position: str = "bottom"
    margin_v: int = 24
    output_suffix: str = "-legendado"
    dry_run: bool = True

    def validate(self) -> None:
        if not self.font_name.strip():
            raise BurnInError("font_name não pode ser vazio (ex.: 'DejaVu Sans').")
        if any(c in self.font_name for c in ",:'\"\\") or not self.font_name.isprintable():
            raise BurnInError(
                "font_name não pode conter , : ' \" \\ (quebraria o force_style), "
                f"recebido {self.font_name!r}.")
        if not math.isfinite(self.font_size) or not (
            FONT_SIZE_RANGE[0] <= self.font_size <= FONT_SIZE_RANGE[1]
        ):
            raise BurnInError(
                f"font_size deve estar em [{FONT_SIZE_RANGE[0]:g}, "
                f"{FONT_SIZE_RANGE[1]:g}] pt, recebido {self.font_size!r}."
            )
        for name in ("primary_color", "outline_color"):
            value = getattr(self, name)
            if not _HEX_COLOR_RE.match(value or ""):
                raise BurnInError(
                    f"{name} deve ser cor hex #RRGGBB (ex.: #FFFF00), "
                    f"recebido {value!r}."
                )
        if not math.isfinite(self.outline_width) or not (
            OUTLINE_RANGE[0] <= self.outline_width <= OUTLINE_RANGE[1]
        ):
            raise BurnInError(
                f"outline_width deve estar em [{OUTLINE_RANGE[0]:g}, "
                f"{OUTLINE_RANGE[1]:g}], recebido {self.outline_width!r}."
            )
        if self.position not in POSITIONS:
            raise BurnInError(
                f"position deve ser um de {POSITIONS}, recebido {self.position!r}."
            )
        if not MARGIN_V_RANGE[0] <= self.margin_v <= MARGIN_V_RANGE[1]:
            raise BurnInError(
                f"margin_v deve estar em [{MARGIN_V_RANGE[0]}, "
                f"{MARGIN_V_RANGE[1]}] px, recebido {self.margin_v!r}."
            )
        if not self.output_suffix or "/" in self.output_suffix or "\\" in self.output_suffix:
            raise BurnInError(
                "output_suffix deve ser um sufixo simples de nome de arquivo "
                f"(ex.: '-legendado'), recebido {self.output_suffix!r}."
            )


# ------------------------------------------------------------- legenda


def parse_srt_cues(text: str) -> list[dict]:
    """Extrai cues de um SRT: [{start_s, end_s, text}]. Tolerante a BOM/CRLF."""
    cues = []
    blocks = re.split(r"\n\s*\n", text.replace("\r\n", "\n").lstrip("\ufeff"))
    for block in blocks:
        lines = [ln for ln in block.split("\n") if ln.strip()]
        if not lines:
            continue
        time_idx = next(
            (i for i, ln in enumerate(lines) if _SRT_TIME_RE.search(ln)), None
        )
        if time_idx is None:
            continue
        m = _SRT_TIME_RE.search(lines[time_idx])
        g = [int(x) for x in m.groups()]
        start = g[0] * 3600 + g[1] * 60 + g[2] + g[3] / 1000.0
        end = g[4] * 3600 + g[5] * 60 + g[6] + g[7] / 1000.0
        body = " ".join(lines[time_idx + 1 :]).strip()
        cues.append({"start_s": start, "end_s": end, "text": body})
    return cues


def subtitle_summary(path: Path) -> dict:
    """Conta cues/duração da legenda; .ass/.vtt só contagem aproximada."""
    if not path.is_file():
        raise BurnInError(f"Arquivo de legenda não encontrado: {path}", 4)
    if path.suffix.lower() not in SUBTITLE_EXTS:
        raise BurnInError(
            f"Legenda deve ser {'/'.join(SUBTITLE_EXTS)}, recebido {path.name!r}. "
            "Exporte a faixa de legendas do editor como .srt e tente de novo.",
            4,
        )
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    if path.suffix.lower() == ".srt":
        cues = parse_srt_cues(text)
        if not cues:
            raise BurnInError(
                f"Nenhuma cue válida em {path.name}: confira se é um SRT com "
                "linhas 'HH:MM:SS,mmm --> HH:MM:SS,mmm'.",
                4,
            )
        bad = [c for c in cues if c["end_s"] <= c["start_s"]]
        return {
            "cue_count": len(cues),
            "first_start_s": cues[0]["start_s"],
            "last_end_s": max(c["end_s"] for c in cues),
            "invalid_cues": len(bad),
        }
    marker = "Dialogue:" if path.suffix.lower() in (".ass", ".ssa") else "-->"
    return {
        "cue_count": text.count(marker),
        "first_start_s": None,
        "last_end_s": None,
        "invalid_cues": 0,
    }


# ------------------------------------------------------------- estilo/comando


def hex_to_ass_color(hex_color: str) -> str:
    """#RRGGBB -> &HAABBGGRR (formato de cor do ASS, alfa 00 = opaco)."""
    r, g, b = hex_color[1:3], hex_color[3:5], hex_color[5:7]
    return f"&H00{b}{g}{r}".upper()


def force_style(params: BurnInParams) -> str:
    """force_style do filtro subtitles (libass), campos separados por vírgula."""
    border_style = 3 if params.box else 1  # 3 = caixa opaca atrás do texto
    fields = [
        f"FontName={params.font_name}",
        f"FontSize={params.font_size:g}",
        f"PrimaryColour={hex_to_ass_color(params.primary_color)}",
        f"OutlineColour={hex_to_ass_color(params.outline_color)}",
        f"BackColour={hex_to_ass_color(params.outline_color)}",
        f"Bold={-1 if params.bold else 0}",
        f"BorderStyle={border_style}",
        f"Outline={params.outline_width:g}",
        "Shadow=0",
        f"Alignment={ASS_ALIGNMENT[params.position]}",
        f"MarginV={params.margin_v}",
    ]
    return ",".join(fields)


def escape_filter_path(path: str) -> str:
    """Escapa caminho para dentro de filtro ffmpeg (subtitles=filename=...).

    Dois níveis: o parser de filtros (\\ : ') e, dentro de aspas simples,
    o próprio libass. Caminho absoluto com ':' (Windows) e espaços são os
    casos que quebram sem escape.
    """
    escaped = path.replace("\\", "\\\\").replace(":", "\\:").replace("'", "\\'")
    return escaped


def build_ffmpeg_command(
    video: Path, subtitles: Path, output: Path, params: BurnInParams
) -> list[str]:
    style = force_style(params).replace("'", "\\'")
    vf = (
        f"subtitles=filename='{escape_filter_path(str(subtitles))}'"
        f":force_style='{style}'"
    )
    return [
        "ffmpeg", "-hide_banner", "-y",
        "-i", str(video),
        "-vf", vf,
        "-c:a", "copy",
        str(output),
    ]


def output_path_for(video: Path, params: BurnInParams) -> Path:
    return video.with_name(video.stem + params.output_suffix + video.suffix)


def confirm_token(plan_core: dict) -> str:
    """Hash curto do plano: a confirmação final amarra o 'sim' a ESTE plano."""
    canonical = json.dumps(plan_core, sort_keys=True, ensure_ascii=False)
    return hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]


# ------------------------------------------------------------- wizard/plano

WIZARD_STEPS = [
    {"step": "selector", "kind": "native-selector",
     "label": {"pt-BR": "Escolher vídeo e legenda", "en": "Pick video and subtitles"},
     "parameter": None},
    {"step": "font_name", "kind": "parameter", "parameter": "font_name"},
    {"step": "font_size", "kind": "parameter", "parameter": "font_size"},
    {"step": "primary_color", "kind": "parameter", "parameter": "primary_color"},
    {"step": "outline_color", "kind": "parameter", "parameter": "outline_color"},
    {"step": "outline_width", "kind": "parameter", "parameter": "outline_width"},
    {"step": "bold", "kind": "parameter", "parameter": "bold"},
    {"step": "box", "kind": "parameter", "parameter": "box"},
    {"step": "position", "kind": "parameter", "parameter": "position"},
    {"step": "margin_v", "kind": "parameter", "parameter": "margin_v"},
    {"step": "output_suffix", "kind": "parameter", "parameter": "output_suffix"},
    {"step": "confirmation", "kind": "confirmation", "parameter": None,
     "label": {"pt-BR": "Confirmar e queimar a legenda",
               "en": "Confirm and burn in the subtitles"},
     "shows": ["summary", "warnings", "ffmpeg_command", "output_path"]},
]


def build_plan(video: Path, subtitles: Path, params: BurnInParams) -> dict:
    params.validate()
    if not video.is_file():
        raise BurnInError(f"Vídeo de entrada não encontrado: {video}", 4)
    summary = subtitle_summary(subtitles)
    output = output_path_for(video, params)
    warnings = []
    if summary["invalid_cues"]:
        warnings.append(
            f"{summary['invalid_cues']} cue(s) com fim <= início serão "
            "ignoradas pelo libass; corrija o SRT se faltar legenda."
        )
    if output.exists():
        warnings.append(f"A saída {output.name} já existe e será sobrescrita.")
    if shutil.which("ffmpeg") is None:
        warnings.append(
            "ffmpeg não encontrado no PATH: o plano é válido, mas aplicar "
            "exige ffmpeg com libass instalado."
        )
    core = {
        "script": SCRIPT_ID,
        "schema_version": PLAN_SCHEMA_VERSION,
        "input": str(video),
        "subtitles": str(subtitles),
        "output": str(output),
        # dry_run fora do token: confirmar o plano nao pode mudar o hash dele.
        "params": {k: v for k, v in asdict(params).items() if k != "dry_run"},
        "subtitle_summary": summary,
        "ffmpeg_command": build_ffmpeg_command(video, subtitles, output, params),
    }
    plan = dict(core)
    plan.update(
        {
            "dry_run": params.dry_run,
            "applied": False,
            "warnings": warnings,
            "summary": (
                f"Queimar {summary['cue_count']} cue(s) de {subtitles.name} em "
                f"{video.name} -> {output.name} "
                f"({params.font_name} {params.font_size:g}pt, {params.position}"
                f"{', com caixa' if params.box else ''}). "
                "O arquivo original não é alterado."
            ),
            "wizard": {"steps": WIZARD_STEPS, "current": "confirmation"},
            "mcp_equivalent": {
                "note": (
                    "Sem tool MCP de burn-in: o runner executa o "
                    "ffmpeg_command do plano após a confirmação e importa o "
                    "resultado com bin_import; a faixa de legenda original "
                    "continua no projeto."
                ),
                "after_apply": [
                    {"tool": "bin_import", "arguments": {"path": str(output)}}
                ],
            },
        }
    )
    plan["confirm_token"] = confirm_token(core)
    return plan


def apply_plan(plan: dict, token: str | None) -> dict:
    """Confirmação final: só roda com o token deste plano exato."""
    if not token:
        raise BurnInError(
            "Confirmação final ausente: rode sem --apply, confira o resumo e "
            "repita com --apply --confirm <confirm_token do plano>."
        )
    if token != plan["confirm_token"]:
        raise BurnInError(
            "confirm_token não confere com este plano (parâmetros/arquivos "
            "mudaram desde o dry-run?). Gere o plano de novo e confirme o "
            "token novo — nada foi gravado."
        )
    if shutil.which("ffmpeg") is None:
        raise BurnInError(
            "ffmpeg não encontrado no PATH. Instale o ffmpeg com libass "
            "(filtro subtitles) e tente de novo.", 3,
        )
    cmd = plan["ffmpeg_command"]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        tail = "\n".join(proc.stderr.strip().splitlines()[-8:])
        raise BurnInError(f"ffmpeg falhou (código {proc.returncode}):\n{tail}", 3)
    plan = dict(plan)
    plan["applied"] = True
    plan["dry_run"] = False
    return plan


# ------------------------------------------------------------- CLI/self-test


def self_test() -> dict:
    checks = []

    def check(name: str, cond: bool) -> None:
        checks.append({"name": name, "ok": bool(cond)})
        if not cond:
            raise BurnInError(f"self-test falhou: {name}", 3)

    cues = parse_srt_cues(
        "1\n00:00:01,000 --> 00:00:02,500\nOlá, mundo\n\n"
        "2\n00:00:03,000 --> 00:00:04,000\nSegunda\nlinha\n"
    )
    check("srt cues", len(cues) == 2 and cues[0]["end_s"] == 2.5)
    check("ass color", hex_to_ass_color("#FF8000") == "&H000080FF")
    check("escape colon", escape_filter_path(r"C:\v a.mp4") == r"C\:\\v a.mp4")
    p = BurnInParams(box=True, position="top")
    check("box style", "BorderStyle=3" in force_style(p) and "Alignment=8" in force_style(p))
    try:
        BurnInParams(primary_color="vermelho").validate()
        check("bad color rejected", False)
    except BurnInError:
        check("bad color rejected", True)

    with tempfile.TemporaryDirectory() as tmp:
        video = Path(tmp) / "clip.mp4"
        video.write_bytes(b"\x00" * 64)  # plano não decodifica o vídeo
        subs = Path(tmp) / "clip.srt"
        subs.write_text(
            "1\n00:00:00,500 --> 00:00:01,500\nTeste\n", encoding="utf-8"
        )
        plan = build_plan(video, subs, BurnInParams())
        check("plan dry-run", plan["applied"] is False and plan["dry_run"] is True)
        check("plan output suffix", plan["output"].endswith("clip-legendado.mp4"))
        check("wizard one-param steps",
              all(s["kind"] != "parameter" or s["parameter"] for s in WIZARD_STEPS)
              and WIZARD_STEPS[0]["kind"] == "native-selector"
              and WIZARD_STEPS[-1]["kind"] == "confirmation")
        try:
            apply_plan(plan, "token-errado")
            check("wrong token refused", False)
        except BurnInError:
            check("wrong token refused", True)
        try:
            apply_plan(plan, None)
            check("missing token refused", False)
        except BurnInError:
            check("missing token refused", True)
    return {"script": SCRIPT_ID, "self_test": "ok", "checks": checks}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Legenda burn-in (plano + confirmação).")
    ap.add_argument("input", nargs="?", help="vídeo de entrada")
    ap.add_argument("--subtitles", help="arquivo .srt/.ass/.vtt")
    ap.add_argument("--font-name", default=BurnInParams.font_name)
    ap.add_argument("--font-size", type=float, default=BurnInParams.font_size)
    ap.add_argument("--primary-color", default=BurnInParams.primary_color)
    ap.add_argument("--outline-color", default=BurnInParams.outline_color)
    ap.add_argument("--outline-width", type=float, default=BurnInParams.outline_width)
    ap.add_argument("--bold", action="store_true")
    ap.add_argument("--box", action="store_true")
    ap.add_argument("--position", choices=POSITIONS, default=BurnInParams.position)
    ap.add_argument("--margin-v", type=int, default=BurnInParams.margin_v)
    ap.add_argument("--output-suffix", default=BurnInParams.output_suffix)
    ap.add_argument("--wizard", action="store_true", help="lista os passos do wizard")
    ap.add_argument("--apply", action="store_true", help="queima de verdade (exige --confirm)")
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
        if not args.input or not args.subtitles:
            raise BurnInError(
                "Informe o vídeo e a legenda: script.py video.mp4 "
                "--subtitles legenda.srt (ou --wizard/--self-test)."
            )
        params = BurnInParams(
            font_name=args.font_name, font_size=args.font_size,
            primary_color=args.primary_color, outline_color=args.outline_color,
            outline_width=args.outline_width, bold=args.bold, box=args.box,
            position=args.position, margin_v=args.margin_v,
            output_suffix=args.output_suffix, dry_run=not args.apply,
        )
        plan = build_plan(Path(args.input), Path(args.subtitles), params)
        if args.apply:
            plan = apply_plan(plan, args.confirm)
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0
    except BurnInError as exc:
        print(json.dumps({"error": str(exc), "script": SCRIPT_ID},
                         ensure_ascii=False), file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    raise SystemExit(main())
