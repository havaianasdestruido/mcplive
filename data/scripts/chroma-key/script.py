#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Applet de chroma key (sem IA) — seletor nativo, cor do fundo, export com alpha.

Dois caminhos, mesmos parâmetros:
  1. Direto (ffmpeg): chromakey + despill -> WebM VP9 com alpha e/ou
     MOV ProRes 4444 com alpha. Sem modelo, sem rede: só matemática de cor.
  2. Via MCP do mcplive: emite um plano JSON (dry-run) com as chamadas
     `effect_edit add` dos efeitos nativos frei0r.select0r (Chroma Key
     Advanced) + frei0r.keyspillm0pup (Key Spill Mop Up), para o agente/
     runner aplicar no clip da timeline com um undo nomeado.

GUI (tkinter, seletores nativos do sistema):
    python3 script.py --gui
CLI:
    python3 script.py --input fundo-verde.mp4 --sample-corner --format both
    python3 script.py --input clip.mp4 --color 00B140 --tolerance 0.18 \
        --smoothness 0.08 --spill 0.6 --format webm --out-dir out/
    python3 script.py --input clip.mp4 --sample 12,12 --mcp-plan clip:<uuid>
    python3 script.py --self-test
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
from dataclasses import dataclass, field
from pathlib import Path

SCHEMA_VERSION = 1


class ChromaError(Exception):
    def __init__(self, message: str, code: int = 2):
        super().__init__(message)
        self.code = code


# ---------------------------------------------------------------- parâmetros
@dataclass
class ChromaParams:
    color: str = "00FF00"        # RRGGBB do fundo (picker/hex/sample)
    tolerance: float = 0.15      # similarity do chromakey (0.01..1)
    smoothness: float = 0.05     # blend do chromakey (0..1) — borda suave
    spill: float = 0.5           # despill mix (0..1); 0 desliga
    crf: int = 28                # VP9 (0..63, menor = melhor/maior)
    audio: bool = True

    def validate(self) -> "ChromaParams":
        self.color = parse_hex(self.color)
        for name in ("tolerance", "smoothness", "spill"):
            if not math.isfinite(getattr(self, name)):
                raise ChromaError(f"{name} não finito: {getattr(self, name)!r}")
        if isinstance(self.crf, bool) or not isinstance(self.crf, int):
            raise ChromaError(f"crf precisa ser inteiro: {self.crf!r}")
        if not 0.01 <= self.tolerance <= 1.0:
            raise ChromaError(f"tolerance {self.tolerance} fora de 0.01..1 "
                              "(0.10-0.25 costuma bastar; alto demais come o sujeito)")
        if not 0.0 <= self.smoothness <= 1.0:
            raise ChromaError(f"smoothness {self.smoothness} fora de 0..1")
        if not 0.0 <= self.spill <= 1.0:
            raise ChromaError(f"spill {self.spill} fora de 0..1")
        if not 0 <= self.crf <= 63:
            raise ChromaError(f"crf {self.crf} fora de 0..63")
        return self

    @property
    def rgb(self) -> tuple[int, int, int]:
        c = self.color
        return int(c[0:2], 16), int(c[2:4], 16), int(c[4:6], 16)

    @property
    def screen_type(self) -> str | None:
        """despill do ffmpeg só sabe tela verde ou azul."""
        r, g, b = self.rgb
        if g >= r and g >= b and g > 40:
            return "green"
        if b >= r and b >= g and b > 40:
            return "blue"
        return None


def parse_hex(text: str) -> str:
    if not isinstance(text, str):
        raise ChromaError(f"cor inválida {text!r}: use hex RRGGBB, ex. 00B140")
    t = text.strip()
    if t.startswith("#"):
        t = t[1:]
    if t.lower().startswith("0x"):
        t = t[2:]
    if len(t) == 8:  # RRGGBBAA (formato dos efeitos do Kdenlive) -> ignora AA
        t = t[:6]
    if not re.fullmatch(r"[0-9a-fA-F]{6}", t):
        raise ChromaError(f"cor inválida '{text}': use hex RRGGBB, ex. 00B140 ou #00B140")
    return t.upper()


# ------------------------------------------------------------------- ffmpeg
def require(tool: str) -> str:
    path = shutil.which(tool)
    if not path:
        raise ChromaError(f"{tool} não encontrado no PATH — instale o ffmpeg "
                          "(o applet não inventa resultado sem ele)", code=3)
    return path


def run(cmd: list[str], what: str, timeout: float = 1800) -> subprocess.CompletedProcess:
    try:
        proc = subprocess.run(cmd, capture_output=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise ChromaError(f"{what} excedeu {timeout:g}s e foi interrompido", code=3) from None
    except OSError as exc:
        raise ChromaError(f"{what}: não consegui executar {cmd[0]!r}: {exc}", code=3) from None
    if proc.returncode != 0:
        tail = proc.stderr.decode("utf-8", "replace").strip().splitlines()[-6:]
        raise ChromaError(f"{what} falhou (exit {proc.returncode}):\n" + "\n".join(tail), code=3)
    return proc


def probe(path: Path) -> dict:
    require("ffprobe")
    if not path.is_file():
        raise ChromaError(f"arquivo não existe: {path}", code=4)
    proc = run(["ffprobe", "-v", "error", "-show_streams", "-show_format",
                "-of", "json", str(path)], "ffprobe")
    try:
        info = json.loads(proc.stdout)
    except (ValueError, UnicodeDecodeError):
        raise ChromaError(f"ffprobe devolveu JSON inválido para {path}", code=4) from None
    if not isinstance(info, dict) or not isinstance(info.get("streams"), list):
        raise ChromaError(f"ffprobe sem streams para {path}", code=4)
    video = next((s for s in info.get("streams", []) if s.get("codec_type") == "video"), None)
    if video is None:
        raise ChromaError(f"sem stream de vídeo: {path}", code=4)
    info["_video"] = video
    info["_has_audio"] = any(s.get("codec_type") == "audio" for s in info.get("streams", []))
    return info


def filter_chain(p: ChromaParams) -> str:
    """chromakey (YUV) gera alpha; despill limpa o vazamento da cor da tela."""
    chain = [f"chromakey=color=0x{p.color}:similarity={p.tolerance:.4f}:blend={p.smoothness:.4f}"]
    if p.spill > 0 and p.screen_type:
        chain.append(f"despill=type={p.screen_type}:mix={p.spill:.3f}:expand=0")
    return ",".join(chain)


# ------------------------------------------------------- sample da cor (RGB)
def extract_frame_rgb(path: Path, at: float = 0.0) -> tuple[int, int, bytes]:
    require("ffmpeg")
    info = probe(path)
    try:
        w, h = int(info["_video"]["width"]), int(info["_video"]["height"])
    except (KeyError, TypeError, ValueError):
        raise ChromaError(f"vídeo sem dimensões legíveis: {path}", code=4) from None
    if w <= 0 or h <= 0 or w * h > 100_000_000:
        raise ChromaError(f"dimensões absurdas {w}x{h} em {path} (sample recusado)", code=4)
    if not math.isfinite(at) or at < 0:
        raise ChromaError(f"--at inválido: {at!r} (use segundos >= 0)")
    proc = run(["ffmpeg", "-v", "error", "-ss", str(at), "-i", str(path),
                "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
               "extrair frame para sample")
    if len(proc.stdout) < w * h * 3:
        raise ChromaError(f"não consegui ler um frame de {path} em {at}s", code=4)
    return w, h, proc.stdout


def sample_color(path: Path, x: int, y: int, radius: int = 4, at: float = 0.0) -> str:
    """Média RGB numa janela (2r+1)² ao redor de (x,y) — clique no fundo."""
    w, h, buf = extract_frame_rgb(path, at)
    if not (0 <= x < w and 0 <= y < h):
        raise ChromaError(f"sample ({x},{y}) fora do frame {w}x{h}")
    rs = gs = bs = n = 0
    for yy in range(max(0, y - radius), min(h, y + radius + 1)):
        for xx in range(max(0, x - radius), min(w, x + radius + 1)):
            i = (yy * w + xx) * 3
            rs, gs, bs, n = rs + buf[i], gs + buf[i + 1], bs + buf[i + 2], n + 1
    return f"{rs // n:02X}{gs // n:02X}{bs // n:02X}"


def sample_corners(path: Path, at: float = 0.0) -> str:
    """Mediana dos 4 cantos: o fundo costuma ocupar os cantos do quadro."""
    w, h, _ = extract_frame_rgb(path, at)
    inset = max(2, min(w, h) // 50)
    colors = [sample_color(path, x, y, radius=inset, at=at)
              for x, y in [(inset, inset), (w - 1 - inset, inset),
                           (inset, h - 1 - inset), (w - 1 - inset, h - 1 - inset)]]
    rgbs = [(int(c[0:2], 16), int(c[2:4], 16), int(c[4:6], 16)) for c in colors]
    med = [sorted(ch)[len(ch) // 2] for ch in zip(*rgbs)]
    return "".join(f"{v:02X}" for v in med)


# ------------------------------------------------------------------- export
FORMATS = {
    "webm": {
        "ext": "webm", "codec": "vp9", "pix_fmt": "yuva420p",
        "label": "WebM VP9 com alpha",
    },
    "mov": {
        "ext": "mov", "codec": "prores", "pix_fmt": "yuva444p10le",
        "label": "MOV ProRes 4444 com alpha",
    },
}


def export(path: Path, p: ChromaParams, fmt: str, out: Path) -> dict:
    require("ffmpeg")
    p.validate()
    if fmt not in FORMATS:
        raise ChromaError(f"formato '{fmt}' desconhecido: use webm, mov ou both")
    info = probe(path)
    try:
        same = path.samefile(out)
    except OSError:
        same = path.resolve() == out.resolve()
    if same:
        raise ChromaError(
            f"saída {out} é o próprio arquivo de entrada; escolha outro "
            "--out-dir/nome (exportar por cima destruiria a fonte)")
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["ffmpeg", "-v", "error", "-y", "-i", str(path),
           "-vf", filter_chain(p)]
    if fmt == "webm":
        # VP9 alpha: yuva420p + auto-alt-ref desligado (senão o alpha some
        # em vários players) + crf com b:v 0 (qualidade constante).
        cmd += ["-c:v", "libvpx-vp9", "-pix_fmt", "yuva420p",
                "-auto-alt-ref", "0", "-crf", str(p.crf), "-b:v", "0",
                "-row-mt", "1"]
        if p.audio and info["_has_audio"]:
            cmd += ["-c:a", "libopus", "-b:a", "128k"]
        else:
            cmd += ["-an"]
    elif fmt == "mov":
        # ProRes 4444: profile 4 do prores_ks, alpha em yuva444p10le.
        cmd += ["-c:v", "prores_ks", "-profile:v", "4",
                "-pix_fmt", "yuva444p10le", "-vendor", "apl0"]
        if p.audio and info["_has_audio"]:
            cmd += ["-c:a", "pcm_s16le"]
        else:
            cmd += ["-an"]
    cmd.append(str(out))
    run(cmd, f"export {fmt}")
    return {"format": fmt, "file": str(out), "bytes": out.stat().st_size,
            "verify": verify_alpha(out)}


def alpha_mean(path: Path, crop: str | None = None, at: float = 0.2) -> float:
    """Média do canal alpha (0..255) num frame, opcionalmente recortado."""
    vf = "alphaextract,format=gray"
    if crop:
        vf = f"crop={crop}," + vf
    vf += ",signalstats,metadata=print:key=lavfi.signalstats.YAVG"
    # WebM/VP9 guarda o alpha como side data (alpha_mode=1): o decoder
    # nativo ignora, só o libvpx-vp9 entrega yuva420p de verdade.
    decoder = ["-c:v", "libvpx-vp9"] if path.suffix.lower() == ".webm" else []
    if not math.isfinite(at) or at < 0:
        raise ChromaError(f"instante de medição inválido: {at!r}")
    try:
        proc = subprocess.run(
            ["ffmpeg", "-v", "info", *decoder, "-ss", str(at), "-i", str(path),
             "-frames:v", "1", "-vf", vf, "-f", "null", "-"],
            capture_output=True, text=True, timeout=300)
    except (subprocess.TimeoutExpired, OSError) as exc:
        raise ChromaError(f"medição de alpha falhou em {path}: {exc}", code=3) from None
    m = re.findall(r"lavfi\.signalstats\.YAVG=([\d.]+)", proc.stderr)
    if not m:
        raise ChromaError(f"não consegui medir alpha de {path} "
                          "(sem canal alpha? confira o pix_fmt no ffprobe)", code=3)
    return float(m[-1])


def verify_alpha(path: Path) -> dict:
    """ffprobe (pix_fmt com alpha) + média do alpha: fundo some, sujeito fica."""
    info = probe(path)
    v = info["_video"]
    pix = v.get("pix_fmt", "")
    # VP9/WebM: pix_fmt aparece yuv420p e o alpha vai em alpha_mode=1
    # (side data); ProRes 4444 mostra yuva444p10le direto.
    alpha_mode = str(v.get("tags", {}).get("alpha_mode", "")) == "1"
    has_alpha = (pix.startswith("yuva") or pix.startswith("rgba")
                 or "alpha" in pix or alpha_mode)
    result = {"codec": v.get("codec_name"), "pix_fmt": pix,
              "alpha_mode": alpha_mode,
              "width": v.get("width"), "height": v.get("height"),
              "has_alpha": has_alpha}
    if has_alpha:
        w, h = int(v["width"]), int(v["height"])
        corner = max(4, min(w, h) // 10)
        result["alpha_corner_mean"] = round(
            alpha_mean(path, crop=f"{corner}:{corner}:0:0"), 2)
        result["alpha_frame_mean"] = round(alpha_mean(path), 2)
        result["transparent_background"] = result["alpha_corner_mean"] < 16
    return result


# ---------------------------------------------------------------- plano MCP
def mcp_plan(p: ChromaParams, clip_id: str = "clip:<uuid>") -> dict:
    """Chamadas effect_edit equivalentes, para aplicar na timeline (dry-run).

    select0r: deltas por canal ~ tolerância; Slope = suavidade da borda.
    keyspillm0pup: Amount 1 = força do despill. Cores no formato do
    Kdenlive: 0xRRGGBBAA.
    """
    p.validate()
    delta = round(min(1.0, p.tolerance * 1.4), 4)
    calls = [{
        "tool": "effect_edit",
        "arguments": {
            "action": "add", "clip_id": clip_id,
            "catalog_id": "frei0r.select0r",
            "params": {
                "Color to select": f"0x{p.color.lower()}ff",
                "Invert selection": "1",
                "Delta R / A / Hue": str(delta),
                "Delta G / B / Chroma": str(delta),
                "Delta B / I / I": str(delta),
                "Slope": str(round(p.smoothness, 4)),
            },
        },
    }]
    if p.spill > 0:
        calls.append({
            "tool": "effect_edit",
            "arguments": {
                "action": "add", "clip_id": clip_id,
                "catalog_id": "frei0r.keyspillm0pup",
                "params": {
                    "Key color": f"0x{p.color.lower()}ff",
                    "Tolerance": str(round(min(1.0, p.tolerance * 1.6), 4)),
                    "Slope": str(round(max(0.05, p.smoothness), 4)),
                    "Operation 1": "1",  # De-Key
                    "Amount 1": str(round(p.spill, 4)),
                },
            },
        })
    return {
        "schema_version": SCHEMA_VERSION, "applied": False, "dry_run": True,
        "kind": "chroma-key", "ai": False,
        "params": {"color": f"#{p.color}", "tolerance": p.tolerance,
                   "smoothness": p.smoothness, "spill": p.spill},
        "mcp_calls": calls,
        "alternative_basic": {
            "tool": "effect_edit",
            "arguments": {"action": "add", "clip_id": clip_id,
                          "catalog_id": "chroma",
                          "params": {"key": f"0x{p.color.lower()}ff",
                                     "variance": str(round(p.tolerance, 4))}},
            "note": "Chroma Key: Basic (MLT chroma) — 1 parâmetro, sem despill; "
                    "use se o select0r não estiver no catálogo.",
        },
        "export_alpha": {
            "webm_vp9": "libvpx-vp9, yuva420p, auto-alt-ref=0",
            "mov_prores4444": "prores_ks profile 4, yuva444p10le",
            "note": "Render da timeline precisa de perfil com alpha; MP4/H.264 "
                    "não guarda transparência (fundo vira preto).",
        },
        "notes": [
            "Aplicar as chamadas em ordem, num undo nomeado; conferir com preview_frame.",
            "clip_id vem de timeline_get; não inventar uuid.",
        ],
    }


# ---------------------------------------------------------------------- GUI
def gui() -> int:  # pragma: no cover - interativo
    """Applet com seletores nativos: arquivo, cor (picker), clique = sample."""
    import tkinter as tk
    from tkinter import colorchooser, filedialog, messagebox, ttk

    root = tk.Tk()
    root.title("mcplive — Chroma Key (sem IA)")
    state = {"path": None, "frame": None, "photo": None, "scale": 1.0}
    color_var = tk.StringVar(value="#00FF00")
    tol, smooth, spill = tk.DoubleVar(value=0.15), tk.DoubleVar(value=0.05), tk.DoubleVar(value=0.5)
    status = tk.StringVar(value="Escolha um vídeo (seletor nativo) e clique no fundo para amostrar a cor.")

    canvas = tk.Canvas(root, width=640, height=360, bg="#222")
    canvas.grid(row=0, column=0, columnspan=4, padx=8, pady=8)

    def params() -> ChromaParams:
        return ChromaParams(color=color_var.get(), tolerance=tol.get(),
                            smoothness=smooth.get(), spill=spill.get()).validate()

    def show_frame() -> None:
        if not state["path"]:
            return
        w, h, buf = extract_frame_rgb(Path(state["path"]))
        state["frame"] = (w, h, buf)
        scale = min(640 / w, 360 / h, 1.0)
        state["scale"] = scale
        ppm = f"P6\n{w} {h}\n255\n".encode() + buf
        photo = tk.PhotoImage(data=ppm)
        if scale < 1.0:
            photo = photo.subsample(max(1, round(1 / scale)))
        state["photo"] = photo
        canvas.config(width=photo.width(), height=photo.height())
        canvas.delete("all")
        canvas.create_image(0, 0, anchor="nw", image=photo)

    def pick_file() -> None:
        path = filedialog.askopenfilename(
            title="Vídeo com fundo colorido",
            filetypes=[("Vídeo", "*.mp4 *.mov *.mkv *.webm *.avi"), ("Todos", "*.*")])
        if path:
            state["path"] = path
            show_frame()
            status.set(path)

    def pick_color() -> None:
        rgb, hexcol = colorchooser.askcolor(color=color_var.get(), title="Cor do fundo")
        if hexcol:
            color_var.set(hexcol.upper())

    def on_click(event) -> None:
        if not state["frame"]:
            return
        x, y = int(event.x / state["scale"]), int(event.y / state["scale"])
        color_var.set("#" + sample_color(Path(state["path"]), x, y))
        status.set(f"Sample em ({x},{y}): {color_var.get()}")

    canvas.bind("<Button-1>", on_click)

    def do_export(fmt: str) -> None:
        if not state["path"]:
            messagebox.showwarning("Chroma", "Escolha um vídeo primeiro.")
            return
        src = Path(state["path"])
        out = filedialog.asksaveasfilename(
            title="Exportar transparente", initialfile=f"{src.stem}-alpha.{FORMATS[fmt]['ext']}",
            defaultextension="." + FORMATS[fmt]["ext"])
        if not out:
            return
        try:
            res = export(src, params(), fmt, Path(out))
            v = res["verify"]
            status.set(f"{out} — {v['codec']} {v['pix_fmt']} alpha_canto={v.get('alpha_corner_mean')}")
        except ChromaError as exc:
            messagebox.showerror("Chroma", str(exc))

    def do_plan() -> None:
        out = filedialog.asksaveasfilename(title="Plano MCP (JSON)",
                                           initialfile="chroma-mcp-plan.json",
                                           defaultextension=".json")
        if out:
            Path(out).write_text(json.dumps(mcp_plan(params()), indent=2, ensure_ascii=False))
            status.set(f"Plano MCP salvo em {out} (dry-run, nada aplicado)")

    row = 1
    ttk.Button(root, text="Abrir vídeo…", command=pick_file).grid(row=row, column=0, padx=4)
    ttk.Button(root, text="Cor do fundo (picker)…", command=pick_color).grid(row=row, column=1, padx=4)
    ttk.Entry(root, textvariable=color_var, width=10).grid(row=row, column=2, padx=4)
    ttk.Button(root, text="Sample nos cantos", command=lambda: state["path"] and
               color_var.set("#" + sample_corners(Path(state["path"])))).grid(row=row, column=3, padx=4)
    for label, var, lo, hi in [("Tolerância", tol, 0.01, 0.6),
                               ("Suavidade da borda", smooth, 0.0, 0.5),
                               ("Spill (despill)", spill, 0.0, 1.0)]:
        row += 1
        ttk.Label(root, text=label).grid(row=row, column=0, sticky="e")
        ttk.Scale(root, variable=var, from_=lo, to=hi, length=320).grid(row=row, column=1, columnspan=2)
        ttk.Label(root, textvariable=var).grid(row=row, column=3)
    row += 1
    ttk.Button(root, text="Exportar WebM VP9 alpha", command=lambda: do_export("webm")).grid(row=row, column=0, padx=4, pady=6)
    ttk.Button(root, text="Exportar MOV ProRes 4444", command=lambda: do_export("mov")).grid(row=row, column=1, padx=4, pady=6)
    ttk.Button(root, text="Plano MCP…", command=do_plan).grid(row=row, column=2, padx=4, pady=6)
    ttk.Label(root, textvariable=status, wraplength=640).grid(row=row + 1, column=0, columnspan=4, padx=8, pady=6)
    root.mainloop()
    return 0


# ----------------------------------------------------------------- self-test
def self_test() -> dict:
    """Vídeo verde sintético (caixa vermelha andando) -> 2 exports + alpha."""
    require("ffmpeg")
    with tempfile.TemporaryDirectory(prefix="chroma-selftest-") as tmp:
        src = Path(tmp) / "verde.mp4"
        # fundo 00B140 (verde de tela realista) + caixa vermelha + tom senoidal
        run(["ffmpeg", "-v", "error", "-y",
             "-f", "lavfi", "-i", "color=c=0x00B140:s=320x240:r=24:d=1",
             "-f", "lavfi", "-i", "color=c=0xD02020:s=90x90:r=24:d=1",
             "-f", "lavfi", "-i", "sine=frequency=440:d=1",
             "-filter_complex", "[0][1]overlay=x='40+80*t':y=80[v]",
             "-map", "[v]", "-map", "2:a",
             "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
             "-shortest", str(src)], "gerar vídeo sintético")
        sampled = sample_corners(src)
        p = ChromaParams(color=sampled, tolerance=0.18, smoothness=0.06,
                         spill=0.6).validate()
        results = {}
        for fmt in ("webm", "mov"):
            out = Path(tmp) / f"alpha.{FORMATS[fmt]['ext']}"
            res = export(src, p, fmt, out)
            v = res["verify"]
            # centro da caixa em t=0.2s: x≈56..146, y=80..170 -> crop 40x40 em 80,105
            center = alpha_mean(out, crop="40:40:80:105")
            v["alpha_subject_mean"] = round(center, 2)
            assert v["has_alpha"], f"{fmt}: pix_fmt sem alpha: {v}"
            assert v["transparent_background"], f"{fmt}: fundo não sumiu: {v}"
            assert center > 200, f"{fmt}: sujeito ficou transparente: {center}"
            results[fmt] = {**res, "verify": v}
        plan = mcp_plan(p, clip_id="clip:00000000-0000-0000-0000-000000000000")
        assert plan["mcp_calls"][0]["arguments"]["catalog_id"] == "frei0r.select0r"
        return {"self_test": "pass", "sampled_corner_color": "#" + sampled,
                "params": {"tolerance": p.tolerance, "smoothness": p.smoothness,
                           "spill": p.spill},
                "exports": {k: {"bytes": r["bytes"], "verify": r["verify"]}
                            for k, r in results.items()},
                "mcp_calls": [c["arguments"]["catalog_id"] for c in plan["mcp_calls"]]}


# ----------------------------------------------------------------------- CLI
def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Chroma key sem IA: applet + CLI + plano MCP")
    ap.add_argument("--gui", action="store_true", help="applet com seletores nativos")
    ap.add_argument("--input", help="vídeo de entrada")
    ap.add_argument("--color", help="cor do fundo em hex RRGGBB (picker/hex)")
    ap.add_argument("--sample", help="amostrar a cor em X,Y do primeiro frame")
    ap.add_argument("--sample-corner", action="store_true", help="amostrar a cor nos cantos")
    ap.add_argument("--at", type=float, default=0.0, help="instante do sample (s)")
    ap.add_argument("--tolerance", type=float, default=0.15)
    ap.add_argument("--smoothness", type=float, default=0.05)
    ap.add_argument("--spill", type=float, default=0.5)
    ap.add_argument("--crf", type=int, default=28, help="qualidade VP9")
    ap.add_argument("--no-audio", action="store_true")
    ap.add_argument("--format", choices=["webm", "mov", "both"], default="both")
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--mcp-plan", metavar="CLIP_ID",
                    help="só emite o plano MCP JSON para este clip_id (dry-run)")
    ap.add_argument("--verify", metavar="ARQUIVO", help="verifica alpha de um arquivo")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args(argv)
    try:
        if args.gui:
            return gui()
        if args.self_test:
            print(json.dumps(self_test(), indent=2, ensure_ascii=False))
            return 0
        if args.verify:
            print(json.dumps(verify_alpha(Path(args.verify)), indent=2))
            return 0
        if not args.input:
            ap.error("--input é obrigatório (ou use --gui / --self-test)")
        src = Path(args.input)
        probe(src)
        if not math.isfinite(args.at) or args.at < 0:
            raise ChromaError(f"--at inválido: {args.at!r} (use segundos >= 0)")
        if args.sample:
            try:
                parts = args.sample.split(",")
                if len(parts) != 2:
                    raise ValueError
                x, y = int(parts[0]), int(parts[1])
            except ValueError:
                raise ChromaError(
                    f"--sample espera X,Y inteiros, veio {args.sample!r}") from None
            color = sample_color(src, x, y, at=args.at)
        elif args.sample_corner:
            color = sample_corners(src, at=args.at)
        elif args.color:
            color = parse_hex(args.color)
        else:
            color = sample_corners(src, at=args.at)  # padrão: fundo nos cantos
        p = ChromaParams(color=color, tolerance=args.tolerance,
                         smoothness=args.smoothness, spill=args.spill,
                         crf=args.crf, audio=not args.no_audio).validate()
        if args.mcp_plan:
            print(json.dumps(mcp_plan(p, clip_id=args.mcp_plan),
                             indent=2, ensure_ascii=False))
            return 0
        fmts = ["webm", "mov"] if args.format == "both" else [args.format]
        out_dir = Path(args.out_dir)
        results = [export(src, p, fmt, out_dir / f"{src.stem}-alpha.{FORMATS[fmt]['ext']}")
                   for fmt in fmts]
        print(json.dumps({"input": str(src), "color": "#" + p.color,
                          "filter": filter_chain(p), "exports": results},
                         indent=2, ensure_ascii=False))
        return 0
    except ChromaError as exc:
        print(json.dumps({"error": str(exc)}, ensure_ascii=False), file=sys.stderr)
        return exc.code


if __name__ == "__main__":
    raise SystemExit(main())
