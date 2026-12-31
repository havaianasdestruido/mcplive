#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Extrai um frame (ou vários, espaçados) como imagem de capa. Opcional: frame mais representativo da janela pelo filtro thumbnail do FFmpeg. Sem IA.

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

# --- applet: thumbnail -------------------------------------------------------
APPLET_ID = "org.mcplive.applet-thumbnail"
APPLET_NAME = "Thumbnail"
APPLET_DESCRIPTION = ("Extrai um frame (ou vários, espaçados) como imagem de capa. "
                      "Opcional: frame mais representativo da janela pelo filtro "
                      "thumbnail do FFmpeg. Sem IA.")

PARAMS = [
    {"name": "input_file", "type": "file", "required": True, "label": "Arquivo de vídeo",
     "help": "Vídeo de entrada (seletor nativo no modo interativo)."},
    {"name": "output_dir", "type": "directory", "default": ".", "label": "Pasta de saída",
     "help": "Pasta que recebe <nome>_thumb.<formato>."},
    {"name": "time_seconds", "type": "duration_seconds", "default": 1.0, "min": 0.0, "max": 86400.0,
     "label": "Instante do frame (s)", "help": "Ignorado quando count > 1 (usa espaçamento)."},
    {"name": "count", "type": "integer", "default": 1, "min": 1, "max": 60,
     "label": "Quantidade de imagens", "help": "Mais de 1 = frames espaçados pela duração."},
    {"name": "width", "type": "integer", "default": 1280, "min": 0, "max": 7680,
     "label": "Largura (px, 0 = original)", "help": "Altura proporcional, sempre par."},
    {"name": "format", "type": "enum", "default": "jpg", "choices": ["jpg", "png", "webp"],
     "label": "Formato da imagem", "help": "jpg para capa, png sem perda, webp leve."},
    {"name": "quality", "type": "integer", "default": 3, "min": 2, "max": 31,
     "label": "Qualidade jpg/webp (2 = melhor, 31 = pior)", "help": "Escala -q:v do FFmpeg."},
    {"name": "representative", "type": "boolean", "default": False,
     "label": "Frame mais representativo da janela",
     "help": "Filtro thumbnail do FFmpeg escolhe o frame típico da janela (sem IA)."},
    {"name": "window_seconds", "type": "duration_seconds", "default": 5.0, "min": 0.1, "max": 600.0,
     "label": "Janela do representativo (s)", "help": "Só usado com representative ligado."},
    {"name": "overwrite", "type": "boolean", "default": False, "label": "Sobrescrever saídas existentes",
     "help": "Sem isto, o applet recusa se alguma saída já existir."},
]

CODEC = {"jpg": "mjpeg", "png": "png", "webp": "libwebp"}


def frame_times(params: dict, duration: float) -> list[float]:
    if params["count"] == 1:
        if params["time_seconds"] >= duration > 0:
            raise AppletError(
                f"instante {params['time_seconds']}s está além da duração ({duration:.2f}s)",
                EXIT_USAGE)
        return [params["time_seconds"]]
    step = duration / params["count"]
    return [round(step * i + step / 2, 3) for i in range(params["count"])]


def build_plan(params: dict, info: dict) -> dict:
    video = stream_of(info, "video")
    if not video:
        raise AppletError("a entrada não tem stream de vídeo", EXIT_USAGE)
    duration = duration_of(info)
    if duration <= 0:
        raise AppletError("não consegui ler a duração da entrada", EXIT_USAGE)
    times = frame_times(params, duration)
    src = Path(params["input_file"])
    out_dir = Path(params["output_dir"])
    if len(times) == 1:
        outputs = [str(out_dir / f"{src.stem}_thumb.{params['format']}")]
    else:
        outputs = [str(out_dir / f"{src.stem}_thumb_{i + 1:03d}.{params['format']}")
                   for i in range(len(times))]
    summary = [f"Entrada: {params['input_file']} ({duration:.2f}s, "
               f"{video.get('width')}x{video.get('height')})"]
    summary += [f"  frame em {t:.2f}s -> {o}" for t, o in zip(times, outputs)]
    if params["representative"]:
        summary.append(f"Representativo: janela de {params['window_seconds']}s por frame.")
    return {"outputs": outputs, "times": times, "summary": summary}


def _fps(info_video: dict) -> float:
    rate = info_video.get("avg_frame_rate") or "25/1"
    try:
        num, den = rate.split("/")
        return float(num) / float(den) if float(den) else 25.0
    except (ValueError, ZeroDivisionError):
        return 25.0


def execute(params: dict, plan: dict) -> dict:
    info = probe(params["input_file"])
    fps = _fps(stream_of(info, "video") or {})
    for when, output in zip(plan["times"], plan["outputs"]):
        filters = []
        seek = when
        if params["representative"]:
            seek = max(0.0, when - params["window_seconds"] / 2)
            frames = max(2, int(round(params["window_seconds"] * fps)))
            filters.append(f"thumbnail={frames}")
        if params["width"]:
            filters.append(f"scale={params['width']}:-2")
        cmd = ["ffmpeg", "-hide_banner", "-v", "error", "-y",
               "-ss", f"{seek:.3f}", "-i", params["input_file"], "-an"]
        if filters:
            cmd += ["-vf", ",".join(filters)]
        cmd += ["-frames:v", "1", "-c:v", CODEC[params["format"]]]
        if params["format"] in ("jpg", "webp"):
            cmd += ["-q:v", str(params["quality"])]
        cmd.append(output)
        ffmpeg_ok(cmd, f"thumbnail em {when}s")
        eprint(f"thumbnail: {output}")
    return {"times": plan["times"]}


if __name__ == "__main__":
    raise SystemExit(main())
