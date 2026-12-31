# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Applet "Cortar silêncio" — determinístico, sem IA.

Detecção por amplitude com ``ffmpeg silencedetect`` (limiar em dB +
tolerância = duração mínima do silêncio). Cada corte guarda um **respiro**
de cada lado, em milissegundos fixos ou como porcentagem do silêncio
detectado (metade de cada lado). Presets preenchem limiar/tolerância/
respiro e continuam editáveis parâmetro a parâmetro.

Ações na confirmação:
- ``plano``: grava o plano JSON (cortes, trechos mantidos, equivalente MCP).
- ``exportar``: gera novo arquivo de áudio já sem os silêncios (ffmpeg).
- ``mcp``: chama ``edit_workflow``/``remove_silences`` no servidor MCP
  (mesmo contrato do script cut-silences da Fase 18: ``silence_ranges``
  em frames já com respiro embutido e ``padding_frames: 0``), aplicando
  no clip selecionado no editor.
"""
from __future__ import annotations

import json
import math
import os
import re
import shutil
import subprocess

from .framework import Applet, Context, Param, Plan
from .mcp_client import McpStdioClient, default_command

PRESETS = {
    # limiar dB, tolerância s, respiro modo, respiro valor
    "suave":     (-50.0, 0.8, "ms", 250.0),
    "padrao":    (-40.0, 0.5, "ms", 120.0),
    "agressivo": (-30.0, 0.3, "ms", 50.0),
    "personalizado": None,
}

MEDIA_TYPES = (("Áudio/vídeo", "*.wav *.mp3 *.m4a *.flac *.ogg *.mp4 *.mkv *.mov *.webm"),
               ("Todos os arquivos", "*.*"))


class SilenceError(RuntimeError):
    pass


# ---------------------------------------------------------------- detecção
def _require(tool: str) -> str:
    path = shutil.which(tool)
    if not path:
        raise SilenceError(
            f"{tool} não encontrado no PATH: instale o ffmpeg para detectar silêncio.")
    return path


def media_duration(path: str) -> float:
    ffprobe = _require("ffprobe")
    proc = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "format=duration",
         "-of", "json", path], capture_output=True, text=True)
    try:
        duration = float(json.loads(proc.stdout)["format"]["duration"])
        if not math.isfinite(duration) or duration <= 0:
            raise ValueError("duração inválida")
        return duration
    except Exception:
        raise SilenceError(
            f"não consegui ler a duração de {path!r} (arquivo de mídia válido?): "
            f"{proc.stderr.strip()[:200]}") from None


_START = re.compile(r"silence_start:\s*([0-9.]+)")
_END = re.compile(r"silence_end:\s*([0-9.]+)")


def parse_silencedetect(stderr: str, duration: float) -> list:
    """[(início, fim), ...] em segundos; silêncio até o EOF fecha na duração."""
    silences, start = [], None
    for line in stderr.splitlines():
        m = _START.search(line)
        if m:
            start = float(m.group(1))
            continue
        m = _END.search(line)
        if m and start is not None:
            silences.append((start, float(m.group(1))))
            start = None
    if start is not None:
        silences.append((start, duration))
    return [(max(0.0, a), min(duration, b)) for a, b in silences if b > a]


def detect_silences(path: str, threshold_db: float, tolerance_s: float) -> tuple:
    """Retorna (duração, [(início, fim), ...]) via ffmpeg silencedetect."""
    ffmpeg = _require("ffmpeg")
    duration = media_duration(path)
    proc = subprocess.run(
        [ffmpeg, "-hide_banner", "-nostats", "-i", path, "-vn",
         "-af", f"silencedetect=noise={threshold_db:g}dB:d={tolerance_s:g}",
         "-f", "null", "-"], capture_output=True, text=True)
    if proc.returncode != 0 and "silence_" not in proc.stderr:
        raise SilenceError(
            f"ffmpeg falhou em {path!r} (tem trilha de áudio?): "
            f"{proc.stderr.strip()[-300:]}")
    return duration, parse_silencedetect(proc.stderr, duration)


# ------------------------------------------------------------------- cortes
def compute_cuts(silences, duration, respiro_mode, respiro_value):
    if not math.isfinite(duration) or duration <= 0:
        raise SilenceError(f"duração inválida: {duration!r}")
    if not math.isfinite(respiro_value) or respiro_value < 0:
        raise SilenceError(f"respiro inválido: {respiro_value!r} (use >= 0)")
    if respiro_mode == "percent" and respiro_value > 100:
        raise SilenceError(f"respiro em % vai até 100 (veio {respiro_value:g}).")
    if respiro_mode not in ("ms", "percent"):
        raise SilenceError(f"modo de respiro desconhecido: {respiro_mode!r}")
    """Aplica o respiro: retorna (cortes, trechos_mantidos) em segundos.

    - ``ms``: respiro fixo de cada lado do corte.
    - ``percent``: mantém ``respiro_value``% do silêncio detectado,
      metade de cada lado (silêncio longo guarda respiro maior).
    """
    cuts = []
    for start, end in silences:
        if respiro_mode == "percent":
            pad = (end - start) * (respiro_value / 100.0) / 2.0
        else:
            pad = respiro_value / 1000.0
        cut = (start + pad, end - pad)
        if cut[1] > cut[0]:  # respiro engoliu o corte: não corta
            cuts.append(cut)
    cuts.sort()
    merged = []
    for cut in cuts:
        if merged and cut[0] <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], cut[1]))
        else:
            merged.append(cut)
    keep, cursor = [], 0.0
    for start, end in merged:
        if start > cursor:
            keep.append((cursor, start))
        cursor = max(cursor, end)
    if cursor < duration:
        keep.append((cursor, duration))
    return merged, keep


def build_plan(values: dict) -> Plan:
    for key in ("limiar_db", "tolerancia_s", "respiro", "fps"):
        if not math.isfinite(values[key]):
            raise SilenceError(f"{key} não finito: {values[key]!r}")
    if values["tolerancia_s"] <= 0 or values["fps"] <= 0:
        raise SilenceError("tolerância e fps precisam ser > 0.")
    if values["respiro_modo"] == "percent" and values["respiro"] > 100:
        raise SilenceError(
            f"respiro em % vai até 100 (veio {values['respiro']:g}); "
            "volte e ajuste, ou troque o modo para ms.")
    path = values["arquivo"]
    duration, silences = detect_silences(
        path, values["limiar_db"], values["tolerancia_s"])
    cuts, keep = compute_cuts(
        silences, duration, values["respiro_modo"], values["respiro"])
    removed = sum(b - a for a, b in cuts)
    fps = values["fps"]
    mcp_args = {
        "action": "remove_silences",
        "silence_ranges": [[round(a * fps), round(b * fps)] for a, b in cuts],
        "padding_frames": 0,  # respiro já embutido nos ranges
    }
    data = {
        "schema_version": 1,
        "applet": "cortar-silencio",
        "arquivo": path,
        "duracao_s": round(duration, 3),
        "parametros": {k: values[k] for k in
                       ("preset", "limiar_db", "tolerancia_s",
                        "respiro_modo", "respiro", "fps", "acao")},
        "silencios_detectados": [[round(a, 3), round(b, 3)] for a, b in silences],
        "cortes": [[round(a, 3), round(b, 3)] for a, b in cuts],
        "trechos_mantidos": [[round(a, 3), round(b, 3)] for a, b in keep],
        "total_removido_s": round(removed, 3),
        "mcp_equivalent": {"tool": "edit_workflow", "arguments": mcp_args},
    }
    summary = [
        f"Duração: {duration:.2f}s — {len(silences)} silêncio(s) detectado(s), "
        f"{len(cuts)} corte(s), remove {removed:.2f}s "
        f"({(removed / duration * 100 if duration else 0):.1f}%).",
    ]
    summary += [f"  corta {a:.2f}s → {b:.2f}s" for a, b in cuts[:12]]
    if len(cuts) > 12:
        summary.append(f"  … e mais {len(cuts) - 12} corte(s).")
    if not cuts:
        summary.append(
            "Nenhum corte: suba o limiar (ex.: -30 dB) ou baixe a tolerância "
            "e volte para ajustar.")
    if values["acao"] == "mcp":
        summary.append("Ação: aplicar via MCP no clip selecionado no editor "
                       "(edit_workflow remove_silences).")
    elif values["acao"] == "exportar":
        summary.append(f"Ação: exportar áudio cortado para {output_path(values)}.")
    else:
        summary.append(f"Ação: só gravar o plano JSON em {output_path(values)}.")
    return Plan(summary=summary, data=data)


def output_path(values: dict) -> str:
    if values.get("arquivo_saida"):
        return values["arquivo_saida"]
    stem, _ext = os.path.splitext(values["arquivo"])
    return stem + (".sem-silencio.wav" if values["acao"] == "exportar"
                   else ".plano-silencio.json")


# ----------------------------------------------------------------- execução
def _guard_output(values) -> str:
    out = output_path(values)
    src = values["arquivo"]
    try:
        same = os.path.samefile(src, out)
    except OSError:
        same = os.path.realpath(src) == os.path.realpath(out)
    if same:
        raise SilenceError(
            f"saída {out!r} é o próprio arquivo de entrada; escolha outro nome "
            "(exportar/plano por cima destruiria a fonte).")
    return out


def _export_audio(values, plan) -> dict:
    ffmpeg = _require("ffmpeg")
    keep = plan.data["trechos_mantidos"]
    if not keep:
        raise SilenceError("nada sobraria após os cortes; ajuste limiar/respiro.")
    out = _guard_output(values)
    if len(keep) == 1 and keep[0][0] == 0 and keep[0][1] >= plan.data["duracao_s"]:
        filt = "[0:a]anull[aout]"
    else:
        parts = "".join(
            f"[0:a]atrim=start={a}:end={b},asetpts=PTS-STARTPTS[k{i}];"
            for i, (a, b) in enumerate(keep))
        filt = parts + "".join(f"[k{i}]" for i in range(len(keep))) + \
            f"concat=n={len(keep)}:v=0:a=1[aout]"
    proc = subprocess.run(
        [ffmpeg, "-y", "-hide_banner", "-nostats", "-i", values["arquivo"],
         "-vn", "-filter_complex", filt, "-map", "[aout]", out],
        capture_output=True, text=True)
    if proc.returncode != 0:
        raise SilenceError(f"ffmpeg falhou ao exportar: {proc.stderr.strip()[-300:]}")
    return {"arquivo_exportado": out,
            "duracao_nova_s": round(media_duration(out), 3),
            "total_removido_s": plan.data["total_removido_s"]}


def execute(values: dict, plan: Plan, ctx: Context) -> dict:
    action = values["acao"]
    if action == "plano":
        out = _guard_output(values)
        tmp = out + ".tmp"
        try:
            with open(tmp, "w", encoding="utf-8") as fh:
                json.dump(plan.data, fh, ensure_ascii=False, indent=2, allow_nan=False)
            os.replace(tmp, out)
        except OSError as exc:
            raise SilenceError(f"não consegui gravar o plano em {out!r}: {exc}") from None
        return {"plano_json": out, "cortes": len(plan.data["cortes"]),
                "total_removido_s": plan.data["total_removido_s"]}
    if action == "exportar":
        return _export_audio(values, plan)
    if action == "mcp":
        if not plan.data["cortes"]:
            raise SilenceError("nenhum corte para aplicar via MCP.")
        client, own = ctx.mcp_client, False
        if client is None:
            client = McpStdioClient(default_command(ctx.mcp_command))
            own = True
        try:
            eq = plan.data["mcp_equivalent"]
            result = client.call_tool(eq["tool"], eq["arguments"])
        finally:
            if own:
                client.close()
        return {"mcp_tool": eq["tool"], "mcp_result": result,
                "cortes": len(plan.data["cortes"])}
    raise SilenceError(f"ação desconhecida: {action!r}")


def _apply_preset(values: dict, changed: str) -> None:
    if changed != "preset":
        return
    preset = PRESETS.get(values["preset"])
    if preset is None:  # personalizado: mantém o que já estava
        return
    (values["limiar_db"], values["tolerancia_s"],
     values["respiro_modo"], values["respiro"]) = preset


def make_applet() -> Applet:
    return Applet(
        id="cortar-silencio",
        title="Cortar silêncio",
        description="Detecta silêncios por amplitude (ffmpeg) e corta com respiro.",
        params=[
            Param("arquivo", "Arquivo de áudio/vídeo", "file",
                  help="Escolha o arquivo; o seletor é o nativo do sistema.",
                  filetypes=MEDIA_TYPES),
            Param("preset", "Preset", "choice", default="padrao",
                  choices=tuple(PRESETS),
                  choice_labels={
                      "suave": "Suave (-50 dB, tolerância 0,8s, respiro 250 ms)",
                      "padrao": "Padrão (-40 dB, tolerância 0,5s, respiro 120 ms)",
                      "agressivo": "Agressivo (-30 dB, tolerância 0,3s, respiro 50 ms)",
                      "personalizado": "Personalizado (ajustar um por um)"},
                  help="O preset preenche os próximos parâmetros; dá para "
                       "editar cada um nas telas seguintes."),
            Param("limiar_db", "Limiar de silêncio", "float", default=-40.0,
                  unit=" dB", minimum=-90, maximum=0,
                  help="Abaixo deste volume conta como silêncio. "
                       "Mais perto de 0 = corta mais (pega sussurro/ruído baixo)."),
            Param("tolerancia_s", "Tolerância (duração mínima do silêncio)",
                  "float", default=0.5, unit=" s", minimum=0.05, maximum=10,
                  help="Silêncios mais curtos que isto são mantidos "
                       "(pausas naturais da fala)."),
            Param("respiro_modo", "Respiro em…", "choice", default="ms",
                  choices=("ms", "percent"),
                  choice_labels={"ms": "Milissegundos fixos de cada lado",
                                 "percent": "Porcentagem do silêncio detectado"},
                  help="Respiro é o silêncio que sobra colado na fala, "
                       "para o corte não soar seco."),
            Param("respiro", "Respiro", "float", default=120.0,
                  minimum=0, maximum=5000,
                  help="Em ms: valor fixo de cada lado. Em %: porcentagem do "
                       "silêncio mantida no total, metade de cada lado "
                       "(use até 100)."),
            Param("fps", "FPS do projeto (para os ranges em frames do MCP)",
                  "float", default=30.0, minimum=1, maximum=240,
                  help="Só importa para a ação MCP; plano/exportação usam segundos."),
            Param("acao", "O que fazer ao confirmar", "choice", default="plano",
                  choices=("plano", "exportar", "mcp"),
                  choice_labels={
                      "plano": "Só gravar o plano JSON (não mexe em nada)",
                      "exportar": "Exportar novo áudio já sem os silêncios",
                      "mcp": "Aplicar via MCP no clip selecionado no editor"}),
            Param("arquivo_saida", "Arquivo de saída (vazio = automático)",
                  "save_file", default="", required=False,
                  help="Para plano/exportar. Vazio gera ao lado do arquivo original.",
                  filetypes=(("JSON/áudio", "*.json *.wav"), ("Todos", "*.*"))),
        ],
        build_plan=build_plan,
        execute=execute,
        on_value_change=_apply_preset,
    )
