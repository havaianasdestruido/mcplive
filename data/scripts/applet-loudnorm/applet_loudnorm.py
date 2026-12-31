#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Normaliza o loudness com o filtro loudnorm do FFmpeg em duas passadas (mede, depois renderiza linear quando dá). Sem IA.

Applet utilitário da Fase 22 do mcplive (sem IA, só FFmpeg).
Fluxo: seletor nativo de arquivo -> parâmetros um por vez, na ordem do
manifesto -> confirmação final com resumo antes de escrever qualquer arquivo.
No MCP/host: primeira chamada devolve o plano (awaiting_confirmation);
só executa com a confirmação do usuário (--yes / confirmed=true).
stdout é sempre JSON; perguntas vão para stderr.
"""
# ---------------------------------------------------------------------------
# Núcleo comum dos applets utilitários (Fase 22). Cada applet é um arquivo
# Python autossuficiente: este núcleo é embutido em cada um para a instalação
# ser "copiar a pasta", sem import entre applets.
#
# Fluxo de interação (vale na GUI, no MCP e no terminal):
#   1. seletor nativo de arquivo para a entrada (kdialog/zenity no Linux,
#      diálogo do sistema via Tk no Windows/macOS; caminho digitado como
#      reserva quando não há seletor — ex.: sessão headless/MCP);
#   2. parâmetros um por vez, na ordem declarada no manifesto, cada um com
#      padrão, faixa/opções e validação imediata;
#   3. confirmação final com resumo do plano antes de escrever qualquer
#      arquivo. No modo não interativo (MCP/scripts) a primeira chamada
#      devolve o plano com status "awaiting_confirmation" e só a chamada
#      com --yes (o confirm_token do host) executa.
# Sem IA: só ffmpeg/ffprobe determinísticos. stdout é sempre JSON;
# perguntas e progresso vão para stderr.
# ---------------------------------------------------------------------------
from __future__ import annotations

import argparse
import json
import math
import os
import shutil
import subprocess
import sys
from pathlib import Path

EXIT_OK = 0
EXIT_RUNTIME = 1
EXIT_USAGE = 2
EXIT_ABORTED = 3  # usuário cancelou ou confirmação final não veio

YES_WORDS = {"s", "sim", "y", "yes"}


class AppletError(Exception):
    def __init__(self, message: str, code: int = EXIT_RUNTIME):
        super().__init__(message)
        self.code = code


class Aborted(Exception):
    pass


def eprint(*args) -> None:
    print(*args, file=sys.stderr, flush=True)


def emit(obj: dict) -> None:
    print(json.dumps(obj, ensure_ascii=False, indent=2, sort_keys=True), flush=True)


def run_cmd(cmd: list[str], timeout: int = 1800) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except FileNotFoundError:
        raise AppletError(f"programa não encontrado: {cmd[0]} (instale o FFmpeg)", EXIT_RUNTIME)
    except subprocess.TimeoutExpired:
        raise AppletError(f"tempo esgotado executando {cmd[0]}", EXIT_RUNTIME)


def ffmpeg_ok(cmd: list[str], what: str) -> subprocess.CompletedProcess:
    proc = run_cmd(cmd)
    if proc.returncode != 0:
        tail = "\n".join(proc.stderr.strip().splitlines()[-8:])
        raise AppletError(f"ffmpeg falhou ({what}):\n{tail}", EXIT_RUNTIME)
    return proc


def probe(path: str) -> dict:
    proc = run_cmd(["ffprobe", "-v", "error", "-show_format", "-show_streams",
                    "-of", "json", path], timeout=120)
    if proc.returncode != 0:
        raise AppletError(f"ffprobe não conseguiu ler a entrada: {path}", EXIT_USAGE)
    return json.loads(proc.stdout or "{}")


def stream_of(info: dict, kind: str) -> dict | None:
    for stream in info.get("streams", []):
        if stream.get("codec_type") == kind:
            return stream
    return None


def duration_of(info: dict) -> float:
    try:
        return float(info.get("format", {}).get("duration") or 0.0)
    except (TypeError, ValueError):
        return 0.0


# --- seletor nativo ---------------------------------------------------------

def _pick_kdialog(kind: str, title: str) -> str | None:
    exe = shutil.which("kdialog")
    if not exe:
        return None
    arg = "--getexistingdirectory" if kind == "directory" else "--getopenfilename"
    proc = subprocess.run([exe, arg, str(Path.home()), "--title", title],
                          capture_output=True, text=True)
    if proc.returncode != 0:
        raise Aborted("seleção cancelada no seletor nativo (kdialog)")
    return proc.stdout.strip() or None


def _pick_zenity(kind: str, title: str) -> str | None:
    exe = shutil.which("zenity")
    if not exe:
        return None
    cmd = [exe, "--file-selection", f"--title={title}"]
    if kind == "directory":
        cmd.append("--directory")
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise Aborted("seleção cancelada no seletor nativo (zenity)")
    return proc.stdout.strip() or None


def _pick_tk(kind: str, title: str) -> str | None:
    if sys.platform not in ("win32", "darwin") and not os.environ.get("DISPLAY"):
        return None
    try:
        import tkinter
        from tkinter import filedialog
    except Exception:
        return None
    try:
        root = tkinter.Tk()
        root.withdraw()
        root.attributes("-topmost", True)
        if kind == "directory":
            chosen = filedialog.askdirectory(title=title)
        else:
            chosen = filedialog.askopenfilename(title=title)
        root.destroy()
    except Exception:
        return None  # sem display utilizável: cai para digitar o caminho
    if not chosen:
        raise Aborted("seleção cancelada no seletor nativo")
    return chosen


def native_pick(kind: str, title: str) -> str | None:
    """Abre o seletor nativo do sistema. None = nenhum seletor disponível
    (quem chama pede o caminho digitado). Aborted = usuário cancelou."""
    if os.environ.get("MCPLIVE_APPLET_NO_NATIVE_SELECTOR"):
        return None
    for picker in (_pick_kdialog, _pick_zenity, _pick_tk):
        chosen = picker(kind, title)
        if chosen:
            return chosen
    return None


# --- parâmetros: validação e pergunta um por vez ----------------------------

def defaults() -> dict:
    return {spec["name"]: spec.get("default") for spec in PARAMS}


def coerce(spec: dict, value):
    name, kind = spec["name"], spec["type"]
    try:
        if kind == "boolean":
            if isinstance(value, str):
                if value.strip().lower() in YES_WORDS | {"true", "1"}:
                    return True
                if value.strip().lower() in {"n", "nao", "não", "no", "false", "0"}:
                    return False
                raise ValueError
            return bool(value)
        if kind == "integer":
            value = int(value)
        elif kind in ("number", "duration_seconds"):
            value = float(value)
        elif kind in ("string", "enum", "file", "directory"):
            value = str(value).strip()
    except (TypeError, ValueError, OverflowError):
        raise AppletError(f"parâmetro {name}: valor inválido {value!r}", EXIT_USAGE)
    if kind == "enum" and value not in spec["choices"]:
        raise AppletError(
            f"parâmetro {name}: escolha uma de {spec['choices']} (veio {value!r})", EXIT_USAGE)
    if kind in ("number", "duration_seconds") and not math.isfinite(value):
        raise AppletError(f"parâmetro {name}: deve ser finito (veio {value})", EXIT_USAGE)
    if kind in ("integer", "number", "duration_seconds"):
        if spec.get("min") is not None and value < spec["min"]:
            raise AppletError(f"parâmetro {name}: mínimo {spec['min']} (veio {value})", EXIT_USAGE)
        if spec.get("max") is not None and value > spec["max"]:
            raise AppletError(f"parâmetro {name}: máximo {spec['max']} (veio {value})", EXIT_USAGE)
    if kind == "string" and not value:
        raise AppletError(f"parâmetro {name}: não pode ser vazio", EXIT_USAGE)
    return value


def validate(params: dict) -> dict:
    merged = defaults()
    merged.update({k: v for k, v in params.items() if v is not None})
    out = {}
    for spec in PARAMS:
        value = merged.get(spec["name"])
        if value is None or value == "":
            if spec.get("required"):
                raise AppletError(f"parâmetro obrigatório faltando: {spec['name']}", EXIT_USAGE)
            out[spec["name"]] = spec.get("default")
        else:
            out[spec["name"]] = coerce(spec, value)
    input_path = Path(out["input_file"]).expanduser()
    if not input_path.is_file():
        raise AppletError(f"arquivo de entrada não existe: {out['input_file']}", EXIT_USAGE)
    out["input_file"] = str(input_path)
    out_dir = Path(out["output_dir"]).expanduser()
    out["output_dir"] = str(out_dir)
    return out


def _describe(spec: dict, current) -> str:
    bits = [spec["label"]]
    if spec["type"] == "enum":
        bits.append("opções: " + "/".join(spec["choices"]))
    if spec.get("min") is not None or spec.get("max") is not None:
        bits.append(f"faixa {spec.get('min')}..{spec.get('max')}")
    if spec.get("unit"):
        bits.append(spec["unit"])
    bits.append(f"[Enter = {current!r}]")
    return " — ".join(bits) + ": "


def prompt_param(spec: dict, current):
    """Pergunta UM parâmetro, valida e repete se estiver inválido."""
    while True:
        try:
            print(_describe(spec, current), end="", file=sys.stderr, flush=True)
            raw = input().strip()
        except EOFError:
            raise Aborted("entrada encerrada durante as perguntas")
        if raw == "":
            return current
        if raw == "?" and spec["type"] in ("file", "directory"):
            chosen = native_pick(spec["type"], spec["label"])
            if chosen:
                return chosen
            eprint("  (nenhum seletor nativo disponível; digite o caminho)")
            continue
        try:
            return coerce(spec, raw)
        except AppletError as err:
            eprint(f"  {err} — tente de novo.")


def wizard(params: dict) -> dict:
    """Seletor nativo para a entrada + parâmetros um por vez, na ordem do
    manifesto. Devolve os parâmetros completos (sem confirmar ainda)."""
    eprint(f"== {APPLET_NAME} ==")
    if not params.get("input_file"):
        chosen = native_pick("file", f"{APPLET_NAME}: escolha o arquivo de entrada")
        if chosen:
            params["input_file"] = chosen
            eprint(f"Entrada: {chosen}")
    for spec in PARAMS:
        current = params.get(spec["name"], spec.get("default"))
        if spec["name"] == "input_file" and current:
            continue  # já veio do seletor nativo ou da linha de comando
        if spec["type"] in ("file", "directory"):
            eprint("  (digite ? para abrir o seletor nativo)")
        params[spec["name"]] = prompt_param(spec, current)
    return params


def confirm_final(summary: list[str]) -> bool:
    eprint("\n--- Resumo (nada foi escrito ainda) ---")
    for line in summary:
        eprint(f"  {line}")
    try:
        print("Confirmar e executar? [s/N] ", end="", file=sys.stderr, flush=True)
        answer = input().strip().lower()
    except EOFError:
        return False
    return answer in YES_WORDS


# --- plano / execução -------------------------------------------------------

def make_plan(params: dict) -> dict:
    info = probe(params["input_file"])
    plan = build_plan(params, info)
    outputs = plan["outputs"]
    conflicts = [o for o in outputs if Path(o).exists()]
    plan.update({
        "applet": APPLET_ID,
        "params": params,
        "conflicts": conflicts,
    })
    if conflicts and not params.get("overwrite"):
        raise AppletError(
            "saída já existe (use overwrite para substituir): " + ", ".join(conflicts),
            EXIT_USAGE)
    if conflicts:
        plan["summary"].append(f"ATENÇÃO: {len(conflicts)} arquivo(s) serão sobrescritos.")
    return plan


def do_execute(params: dict, plan: dict) -> dict:
    try:
        Path(params["output_dir"]).mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        raise AppletError(f"pasta de saída inválida: {params['output_dir']} ({exc.strerror or exc})", EXIT_USAGE) from None
    try:
        result = execute(params, plan)
    except AppletError:
        for path in plan.get("outputs", []):  # não deixar saída vazia de falha
            p = Path(path)
            if p.is_file() and p.stat().st_size == 0:
                p.unlink(missing_ok=True)
        raise
    outputs = []
    for path in plan["outputs"]:
        p = Path(path)
        outputs.append({"path": str(p), "bytes": p.stat().st_size if p.is_file() else 0})
    result.update({"status": "ok", "applet": APPLET_ID, "params": params, "outputs": outputs})
    return result


def run(ctx, params: dict) -> dict:
    """Entrada do host (GUI/MCP, api.md da Fase 18): mesmos parâmetros do
    manifesto. Sem params['confirmed'] devolve o plano aguardando a
    confirmação final do usuário; com dry_run devolve só o plano."""
    params = dict(params or {})
    dry_run = bool(params.pop("dry_run", False))
    confirmed = bool(params.pop("confirmed", False))
    clean = validate(params)
    plan = make_plan(clean)
    if dry_run:
        return {**plan, "status": "dry_run"}
    if not confirmed:
        return {**plan, "status": "awaiting_confirmation"}
    if ctx is not None and hasattr(ctx, "log"):
        ctx.log(f"{APPLET_NAME}: executando após confirmação final")
    return do_execute(clean, plan)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog=APPLET_ID, description=APPLET_DESCRIPTION)
    for spec in PARAMS:
        flag = "--" + spec["name"].replace("_", "-")
        kwargs = {"default": None, "help": spec["help"]}
        if spec["type"] == "boolean":
            kwargs["action"] = argparse.BooleanOptionalAction
        elif spec["type"] == "integer":
            kwargs["type"] = int
        elif spec["type"] in ("number", "duration_seconds"):
            kwargs["type"] = float
        elif spec["type"] == "enum":
            kwargs["choices"] = spec["choices"]
        parser.add_argument(flag, **kwargs)
    parser.add_argument("--interactive", action="store_true",
                        help="seletor nativo + parâmetros um por vez + confirmação final")
    parser.add_argument("--yes", action="store_true",
                        help="confirmação final já dada (host MCP/GUI); sem ela, só devolve o plano")
    parser.add_argument("--dry-run", action="store_true",
                        help="só devolve o plano em JSON, sem escrever nada")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    given = {spec["name"]: getattr(args, spec["name"]) for spec in PARAMS
             if getattr(args, spec["name"]) is not None}
    interactive = args.interactive or (not given.get("input_file") and sys.stdin.isatty())
    try:
        if interactive:
            params = validate(wizard({**defaults(), **given}))
            plan = make_plan(params)
            if args.dry_run:
                emit({**plan, "status": "dry_run"})
                return EXIT_OK
            if not args.yes and not confirm_final(plan["summary"]):
                emit({"status": "aborted", "applet": APPLET_ID,
                      "message": "cancelado na confirmação final; nada foi escrito"})
                return EXIT_ABORTED
        else:
            params = validate({**defaults(), **given})
            plan = make_plan(params)
            if args.dry_run:
                emit({**plan, "status": "dry_run"})
                return EXIT_OK
            if not args.yes:
                emit({**plan, "status": "awaiting_confirmation",
                      "message": "confirmação final pendente: repita com --yes para executar"})
                return EXIT_ABORTED
        emit(do_execute(params, plan))
        return EXIT_OK
    except Aborted as err:
        emit({"status": "aborted", "applet": APPLET_ID, "message": str(err)})
        return EXIT_ABORTED
    except AppletError as err:
        emit({"status": "error", "applet": APPLET_ID, "message": str(err)})
        return err.code

# --- applet: normalizar áudio (loudnorm, EBU R128) ---------------------------
import re

APPLET_ID = "org.mcplive.applet-loudnorm"
APPLET_NAME = "Normalizar áudio (loudnorm)"
APPLET_DESCRIPTION = ("Normaliza o loudness com o filtro loudnorm do FFmpeg em duas "
                      "passadas (mede, depois renderiza linear quando dá). Sem IA.")

PARAMS = [
    {"name": "input_file", "type": "file", "required": True, "label": "Arquivo de entrada",
     "help": "Áudio ou vídeo com áudio (seletor nativo no modo interativo)."},
    {"name": "output_dir", "type": "directory", "default": ".", "label": "Pasta de saída",
     "help": "Pasta que recebe <nome>_loudnorm.<ext>."},
    {"name": "target_lufs", "type": "number", "default": -14.0, "min": -70.0, "max": -5.0,
     "label": "Loudness alvo (LUFS)", "help": "-14 YouTube/Reels/TikTok, -16 podcast, -23 broadcast."},
    {"name": "true_peak", "type": "number", "default": -1.0, "min": -9.0, "max": 0.0,
     "label": "Teto de true peak (dBTP)", "help": "Pico máximo permitido na saída."},
    {"name": "lra", "type": "number", "default": 11.0, "min": 1.0, "max": 50.0,
     "label": "Faixa de loudness alvo (LU)", "help": "LRA passado ao loudnorm."},
    {"name": "keep_video", "type": "boolean", "default": True, "label": "Manter o vídeo (cópia)",
     "help": "Se a entrada tem vídeo, copia a imagem e só normaliza o áudio."},
    {"name": "overwrite", "type": "boolean", "default": False, "label": "Sobrescrever saída existente",
     "help": "Sem isto, o applet recusa se a saída já existir."},
]

AUDIO_CODEC = {".mp4": "aac", ".m4a": "aac", ".mkv": "aac", ".mov": "aac",
               ".mp3": "libmp3lame", ".wav": "pcm_s16le", ".flac": "flac",
               ".ogg": "libvorbis", ".opus": "libopus", ".webm": "libopus"}


def loudnorm_filter(params: dict, measured: dict | None = None) -> str:
    base = (f"loudnorm=I={params['target_lufs']}:TP={params['true_peak']}"
            f":LRA={params['lra']}")
    if measured is None:
        return base + ":print_format=json"
    linear = "true" if measured["_linear"] else "false"
    return (base + f":measured_I={measured['input_i']}:measured_TP={measured['input_tp']}"
            f":measured_LRA={measured['input_lra']}"
            f":measured_thresh={measured['input_thresh']}"
            f":offset={measured['target_offset']}:linear={linear}")


def measure(params: dict) -> dict:
    proc = ffmpeg_ok(["ffmpeg", "-hide_banner", "-i", params["input_file"], "-vn",
                      "-af", loudnorm_filter(params), "-f", "null", "-"],
                     "medição loudnorm")
    blocks = re.findall(r"\{[^{}]*\"input_i\"[^{}]*\}", proc.stderr, re.S)
    if not blocks:
        raise AppletError("loudnorm não devolveu a medição (áudio silencioso?)", EXIT_RUNTIME)
    measured = json.loads(blocks[-1])
    gain = params["target_lufs"] - float(measured["input_i"])
    predicted_tp = float(measured["input_tp"]) + gain
    measured["_gain_db"] = round(gain, 2)
    measured["_predicted_tp"] = round(predicted_tp, 2)
    measured["_linear"] = predicted_tp <= params["true_peak"]
    return measured


def build_plan(params: dict, info: dict) -> dict:
    if not stream_of(info, "audio"):
        raise AppletError("a entrada não tem stream de áudio", EXIT_USAGE)
    measured = measure(params)
    src = Path(params["input_file"])
    ext = src.suffix.lower() if src.suffix.lower() in AUDIO_CODEC else ".m4a"
    output = str(Path(params["output_dir"]) / f"{src.stem}_loudnorm{ext}")
    has_video = bool(stream_of(info, "video")) and params["keep_video"]
    summary = [
        f"Entrada: {params['input_file']}",
        f"Medido: {measured['input_i']} LUFS, true peak {measured['input_tp']} dBTP",
        f"Alvo: {params['target_lufs']} LUFS / {params['true_peak']} dBTP "
        f"(ganho {measured['_gain_db']:+.2f} dB, "
        f"{'linear' if measured['_linear'] else 'dinâmico — linear estouraria o teto'})",
        f"Saída: {output}" + (" (vídeo copiado)" if has_video else " (só áudio)"),
    ]
    return {"outputs": [output], "measured": measured, "has_video": has_video,
            "summary": summary}


def execute(params: dict, plan: dict) -> dict:
    output = plan["outputs"][0]
    codec = AUDIO_CODEC[Path(output).suffix.lower()]
    cmd = ["ffmpeg", "-hide_banner", "-v", "error", "-y", "-i", params["input_file"]]
    if plan["has_video"]:
        cmd += ["-map", "0:v:0", "-map", "0:a:0", "-c:v", "copy"]
    else:
        cmd += ["-vn"]
    cmd += ["-af", loudnorm_filter(params, plan["measured"]),
            "-ar", "48000", "-c:a", codec]
    if codec in ("aac", "libmp3lame", "libvorbis", "libopus"):
        cmd += ["-b:a", "192k"]
    cmd.append(output)
    ffmpeg_ok(cmd, "render loudnorm")
    return {"measured": plan["measured"]}


if __name__ == "__main__":
    raise SystemExit(main())
