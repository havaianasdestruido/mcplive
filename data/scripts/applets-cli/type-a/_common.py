"""Utilidades compartilhadas dos applets tipo A (Fase 23, mcplive).

Sem IA: tudo é ffmpeg/ffprobe determinístico. Cada applet é um CLI
independente que importa este módulo (mesma pasta).
"""
from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path


class AppletError(Exception):
    """Erro amigável: mensagem vai para stderr (ou JSON) e exit code 1."""


class JsonArgumentParser(argparse.ArgumentParser):
    """Argparse que honra --json também em erro de uso/--help (fuzz a16):
    com --json, stdout é sempre um único objeto JSON."""

    def error(self, message):
        if "--json" in sys.argv:
            print(json.dumps({"ok": False, "error": message}, ensure_ascii=False))
            raise SystemExit(2)
        super().error(message)

    def print_help(self, file=None):
        if "--json" in sys.argv:
            print(json.dumps({"ok": True, "help": self.format_help()},
                             ensure_ascii=False))
            return
        super().print_help(file)


def make_parser(**kwargs) -> JsonArgumentParser:
    return JsonArgumentParser(**kwargs)


def require_tools(*tools: str) -> None:
    missing = [t for t in tools if shutil.which(t) is None]
    if missing:
        raise AppletError(
            f"ferramenta(s) não encontrada(s) no PATH: {', '.join(missing)}. "
            "Instale o ffmpeg (https://ffmpeg.org/download.html)."
        )


def add_common_args(parser: argparse.ArgumentParser, *, overwrite: bool = True) -> None:
    parser.add_argument("--json", action="store_true",
                        help="imprime o resultado como JSON em stdout (para scripts/MCP)")
    if overwrite:
        parser.add_argument("-y", "--overwrite", action="store_true",
                            help="sobrescreve o arquivo de saída se ele já existir")
    parser.add_argument("--dry-run", action="store_true",
                        help="mostra o comando ffmpeg que seria executado, sem executar")


def check_input(path: str | Path) -> Path:
    p = Path(path)
    try:
        ok = p.is_file()
    except OSError as e:  # nome >255 chars etc.: erro limpo, sem traceback
        raise AppletError(f"arquivo de entrada inválido: {p} ({e.strerror or e})") from None
    if not ok:
        raise AppletError(f"arquivo de entrada não encontrado: {p}")
    return p


def check_output(path: str | Path, overwrite: bool,
                 entrada: str | Path | None = None) -> Path:
    p = Path(path)
    # Saída igual à entrada (mesmo caminho, symlink ou hardlink) faria o
    # ffmpeg -y truncar o original antes de ler: recusar sempre, mesmo -y.
    if entrada is not None:
        inp = Path(entrada)
        mesmo = p.resolve() == inp.resolve()
        if not mesmo and p.exists() and inp.exists():
            try:
                mesmo = p.samefile(inp)
            except OSError:
                mesmo = False
        if mesmo:
            raise AppletError(
                f"a saída seria o próprio arquivo de entrada ({inp}); "
                "escolha outro destino com -o/--saida-dir")
    if p.exists() and not overwrite:
        raise AppletError(f"saída já existe: {p} (use -y/--overwrite para substituir)")
    if p.parent and not p.parent.exists():
        p.parent.mkdir(parents=True, exist_ok=True)
    return p


def default_output(inp: Path, suffix: str, ext: str | None = None) -> Path:
    return inp.with_name(f"{inp.stem}{suffix}{ext or inp.suffix}")


def probe(path: str | Path) -> dict:
    """ffprobe -> dict com format + streams. Erro amigável se não for mídia."""
    require_tools("ffprobe")
    cmd = ["ffprobe", "-v", "error", "-show_format", "-show_streams",
           "-of", "json", str(path)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AppletError(f"ffprobe falhou em {path}: {r.stderr.strip()[:500]}")
    try:
        data = json.loads(r.stdout)
    except json.JSONDecodeError as e:
        raise AppletError(f"ffprobe devolveu JSON inválido para {path}: {e}") from e
    if not data.get("streams"):
        raise AppletError(f"nenhum stream de mídia encontrado em {path}")
    return data


def duration_of(info: dict) -> float:
    try:
        return float(info["format"]["duration"])
    except (KeyError, TypeError, ValueError):
        for s in info.get("streams", []):
            try:
                return float(s["duration"])
            except (KeyError, TypeError, ValueError):
                continue
    raise AppletError("não foi possível determinar a duração da mídia")


def stream_of(info: dict, kind: str) -> dict | None:
    """Primeiro stream do tipo ('video'/'audio'), ignorando capa embutida."""
    for s in info.get("streams", []):
        if s.get("codec_type") != kind:
            continue
        if kind == "video" and s.get("disposition", {}).get("attached_pic"):
            continue
        return s
    return None


def run_ffmpeg(cmd: list[str], *, dry_run: bool = False) -> subprocess.CompletedProcess | None:
    """Executa ffmpeg; em dry-run só devolve None (o chamador reporta o comando)."""
    require_tools("ffmpeg")
    if dry_run:
        return None
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        tail = "\n".join(r.stderr.strip().splitlines()[-8:])
        raise AppletError(f"ffmpeg falhou (exit {r.returncode}):\n{tail}")
    return r


def fmt_cmd(cmd: list[str]) -> str:
    import shlex
    return " ".join(shlex.quote(c) for c in cmd)


def emit(result: dict, as_json: bool, human_lines: list[str]) -> None:
    if as_json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
    else:
        for line in human_lines:
            print(line)


def main_guard(fn) -> None:
    """Ponto de entrada padrão: traduz AppletError/KeyboardInterrupt em exit code.

    Se --json estiver nos argumentos, o erro também sai como JSON em stdout
    (e a mensagem legível em stderr), para quem chama via script/MCP.
    """
    try:
        fn()
    except (AppletError, OSError) as e:
        if "--json" in sys.argv:
            print(json.dumps({"ok": False, "error": str(e)}, ensure_ascii=False))
        print(f"erro: {e}", file=sys.stderr)
        sys.exit(1)
    except KeyboardInterrupt:
        print("interrompido", file=sys.stderr)
        sys.exit(130)


# Codificação padrão de vídeo MP4 (H.264 + AAC), reutilizada pelos applets.
MP4_VIDEO = ["-c:v", "libx264", "-preset", "medium", "-crf", "18",
             "-pix_fmt", "yuv420p", "-movflags", "+faststart"]
MP4_AUDIO = ["-c:a", "aac", "-b:a", "192k"]
