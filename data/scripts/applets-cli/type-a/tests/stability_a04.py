#!/usr/bin/env python3
"""Estabilidade a04 — applets tipo A (Fase 23) além da suíte original.

Mídia 100% sintética (ffmpeg lavfi). Oráculos independentes do código
testado: ffprobe nas saídas, alfa medido por signalstats (canto x centro),
loudness remedido com ebur128 (não o loudnorm do applet), hash de arquivo
preservado em recusas. Uso: python3 tests/stability_a04.py [--keep]
"""
from __future__ import annotations

import hashlib
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = Path(__file__).resolve().parent / "stability-output"
RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    RESULTS.append((name, bool(cond), detail))
    print(f"{'PASS' if cond else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))


def run(cmd: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True)


def applet(name: str, *args: str) -> tuple[int, dict]:
    r = run([sys.executable, str(ROOT / name), *args, "--json"])
    try:
        return r.returncode, json.loads(r.stdout)
    except json.JSONDecodeError:
        return r.returncode, {"ok": None, "_stdout": r.stdout[-300:], "_stderr": r.stderr[-300:]}


def probe(path: Path) -> dict:
    r = run(["ffprobe", "-v", "error", "-show_format", "-show_streams",
             "-of", "json", str(path)])
    return json.loads(r.stdout) if r.returncode == 0 else {}


def stream(path: Path, kind: str) -> dict:
    return next((s for s in probe(path).get("streams", [])
                 if s["codec_type"] == kind), {})


def dur(path: Path) -> float:
    return float(probe(path)["format"]["duration"])


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def alpha_at(path: Path, crop: str) -> float:
    dec = ["-c:v", "libvpx-vp9"] if path.suffix == ".webm" else []
    r = run(["ffmpeg", "-v", "info", *dec, "-i", str(path), "-frames:v", "1",
             "-vf", f"crop={crop},alphaextract,format=gray,signalstats,"
                    "metadata=print:key=lavfi.signalstats.YAVG",
             "-f", "null", "-"])
    m = re.search(r"YAVG=([\d.]+)", r.stderr + r.stdout)
    return float(m.group(1)) if m else -1.0


def ebur128_lufs(path: Path) -> float:
    """Medição independente: filtro ebur128, integrated loudness."""
    r = run(["ffmpeg", "-hide_banner", "-nostats", "-i", str(path),
             "-vn", "-af", "ebur128", "-f", "null", "-"])
    m = re.findall(r"I:\s+(-?[\d.]+) LUFS", r.stderr)
    return float(m[-1]) if m else float("nan")


def gen() -> Path:
    media = OUT / "media"
    media.mkdir(parents=True, exist_ok=True)
    specs = {
        "base.mp4": ["-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30:duration=4",
                     "-f", "lavfi", "-i", "sine=frequency=440:duration=4",
                     "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"],
        "chroma.mp4": ["-f", "lavfi", "-i", "color=c=0x00FF00:size=320x240:rate=30:duration=2",
                       "-f", "lavfi", "-i", "sine=frequency=440:duration=2",
                       "-vf", "drawbox=x=110:y=70:w=100:h=100:color=red:t=fill",
                       "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest"],
        "quieto.mp4": ["-f", "lavfi", "-i", "color=c=black:size=320x240:rate=30:duration=4",
                       "-f", "lavfi", "-i", "sine=frequency=1000:duration=4",
                       "-af", "volume=0.05", "-c:v", "libx264", "-pix_fmt", "yuv420p",
                       "-c:a", "aac", "-shortest"],
        "sem-audio.mp4": ["-f", "lavfi", "-i", "testsrc2=size=320x240:rate=30:duration=2",
                          "-c:v", "libx264", "-pix_fmt", "yuv420p", "-an"],
        "silencio.m4a": ["-f", "lavfi", "-i", "anullsrc=r=48000", "-t", "2",
                         "-c:a", "aac"],
    }
    for nome, args in specs.items():
        r = run(["ffmpeg", "-y", "-v", "error", *args, str(media / nome)])
        assert r.returncode == 0, (nome, r.stderr)
    (media / "corrompido.mp4").write_bytes(b"isto nao e um mp4" * 64)
    shutil.copy(media / "base.mp4", media / "vídeo com espaços.mp4")
    return media


def main() -> int:
    # sempre do zero (saídas antigas recusariam sobrescrita); --keep só
    # preserva a pasta DEPOIS da rodada, para inspeção
    if OUT.exists():
        shutil.rmtree(OUT)
    media = gen()
    work = OUT / "trabalho"
    work.mkdir(parents=True, exist_ok=True)
    base, chroma, quieto = media / "base.mp4", media / "chroma.mp4", media / "quieto.mp4"

    # --- ffprobe nas saídas de cada applet MP4 direto ---
    rc, r = applet("velocidade.py", str(base), "--fator", "1.25",
                   "-o", str(work / "vel.mp4"))
    v, a = stream(work / "vel.mp4", "video"), stream(work / "vel.mp4", "audio")
    check("ffprobe velocidade 1.25x h264/aac 640x360 ~3.2s",
          rc == 0 and v.get("codec_name") == "h264" and a.get("codec_name") == "aac"
          and (v.get("width"), v.get("height")) == (640, 360)
          and abs(dur(work / "vel.mp4") - 3.2) < 0.2,
          f"{v.get('codec_name')}/{a.get('codec_name')} {dur(work/'vel.mp4'):.2f}s")

    rc, r = applet("redimensionar.py", str(base), "--preset", "vertical-720x1280",
                   "--modo", "barras", "-o", str(work / "vert.mp4"))
    v = stream(work / "vert.mp4", "video")
    check("ffprobe redimensionar vertical barras 720x1280",
          rc == 0 and (v.get("width"), v.get("height")) == (720, 1280),
          f"{v.get('width')}x{v.get('height')}")

    rc, r = applet("thumbnail.py", str(base), "--tempo", "1",
                   "-o", str(work / "thumb.png"), "--formato", "png")
    v = stream(work / "thumb.png", "video")
    check("ffprobe thumbnail png", rc == 0 and v.get("codec_name") == "png",
          str(v.get("codec_name")))

    # repetibilidade: 3 execuções, duração/codec estáveis
    durs = []
    for i in range(3):
        rc, _ = applet("velocidade.py", str(base), "--fator", "2",
                       "-o", str(work / f"rep{i}.mp4"), "-y")
        durs.append(dur(work / f"rep{i}.mp4"))
    check("repetibilidade velocidade 2x x3", max(durs) - min(durs) < 0.05,
          "durações=" + ",".join(f"{d:.2f}" for d in durs))

    # nome com espaços/acentos
    rc, _ = applet("velocidade.py", str(media / "vídeo com espaços.mp4"),
                   "--fator", "2", "-o", str(work / "saída ç.mp4"))
    check("nome unicode/espaços", rc == 0 and abs(dur(work / "saída ç.mp4") - 2) < 0.25)

    # --- chroma: alfa canto (fundo) ~0 E centro (caixa) ~255, 2 formatos ---
    rc, r = applet("chroma-key.py", str(chroma), "--formato", "ambos",
                   "--sem-audio", "-y")
    webm, mov = media / "chroma-transparente.webm", media / "chroma-transparente.mov"
    for nome, p, codec in [("webm", webm, "vp9"), ("mov", mov, "prores")]:
        canto, centro = alpha_at(p, "20:20:0:0"), alpha_at(p, "20:20:150:110")
        check(f"chroma {nome} alfa canto~0 centro~255 (ffprobe {codec})",
              rc == 0 and stream(p, "video").get("codec_name") == codec
              and canto < 10 and centro > 245,
              f"canto={canto:.0f} centro={centro:.0f} pix={stream(p,'video').get('pix_fmt')}")

    # chroma ambos: se o 2º destino existe, o 1º NÃO pode ser criado
    parcial = work / "parcial"; parcial.mkdir()
    shutil.copy(chroma, parcial / "chroma.mp4")
    (parcial / "chroma-transparente.mov").write_bytes(b"sentinela")
    rc, r = applet("chroma-key.py", str(parcial / "chroma.mp4"), "--formato", "ambos")
    check("chroma ambos recusa sem efeito parcial",
          rc == 1 and not (parcial / "chroma-transparente.webm").exists()
          and (parcial / "chroma-transparente.mov").read_bytes() == b"sentinela",
          f"rc={rc} webm_existe={(parcial/'chroma-transparente.webm').exists()}")

    # --- loudness: oráculo ebur128 independente, alvo podcast -16 ---
    antes = ebur128_lufs(quieto)
    rc, r = applet("normalizar-loudness.py", str(quieto), "--preset", "podcast",
                   "-o", str(work / "loud.mp4"))
    depois = ebur128_lufs(work / "loud.mp4")
    check("loudness ebur128 independente -> -16 LUFS",
          rc == 0 and abs(depois - (-16)) < 1.0,
          f"antes={antes:.1f} depois={depois:.1f} LUFS (applet mediu "
          f"{r.get('medido', {}).get('integrado_lufs')})")
    check("loudness vídeo copiado (h264 320x240, duração ~4s)",
          stream(work / "loud.mp4", "video").get("codec_name") == "h264"
          and abs(dur(work / "loud.mp4") - 4) < 0.2)

    # silêncio total: erro amigável, JSON válido, sem saída parcial
    alvo_sil = work / "sil-out.m4a"
    rc, r = applet("normalizar-loudness.py", str(media / "silencio.m4a"),
                   "-o", str(alvo_sil))
    check("loudness silêncio total = erro amigável sem saída",
          rc == 1 and r.get("ok") is False and "silêncio" in r.get("error", "")
          and not alvo_sil.exists(), f"rc={rc} erro={str(r.get('error'))[:90]}")

    rc, r = applet("normalizar-loudness.py", str(quieto), "--lra", "-5",
                   "-o", str(work / "lra.mp4"))
    check("loudness --lra fora da faixa validado",
          rc == 1 and "--lra" in r.get("error", ""), str(r.get("error"))[:80])

    # --- recusas que preservam arquivo ---
    sent = work / "sentinela.mp4"; sent.write_bytes(b"nao-apagar")
    h = sha(sent)
    rc, r = applet("velocidade.py", str(base), "--fator", "2", "-o", str(sent))
    check("sobrescrita recusada preserva destino",
          rc == 1 and sha(sent) == h, f"rc={rc}")

    # saída = entrada via symlink (ffmpeg -y truncaria o original)
    orig = work / "orig.mp4"; shutil.copy(base, orig)
    link = work / "link.mp4"; link.symlink_to(orig)
    h = sha(orig)
    rc, r = applet("velocidade.py", str(orig), "--fator", "2", "-o", str(link), "-y")
    check("saída=entrada via symlink recusada, original intacto",
          rc == 1 and sha(orig) == h and abs(dur(orig) - 4) < 0.1,
          f"rc={rc} erro={str(r.get('error'))[:80]}")

    # extrair: início >= fim validado antes do ffmpeg
    rc, r = applet("extrair-audio.py", str(base), "--inicio", "3", "--fim", "1",
                   "-o", str(work / "x.mp3"))
    check("extrair --inicio>=--fim validado",
          rc == 1 and "início" in r.get("error", "") and not (work / "x.mp3").exists(),
          str(r.get("error"))[:80])

    # corrompido / sem áudio: JSON de erro, exit 1, sem traceback
    for nome, app, args in [
            ("corrompido", "velocidade.py", [str(media / "corrompido.mp4"), "--fator", "2"]),
            ("sem-áudio extrair", "extrair-audio.py", [str(media / "sem-audio.mp4")]),
            ("sem-áudio loudness", "normalizar-loudness.py", [str(media / "sem-audio.mp4")])]:
        rc, r = applet(app, *args)
        check(f"erro limpo: {nome}",
              rc == 1 and r.get("ok") is False and "Traceback" not in str(r),
              str(r.get("error"))[:80])

    # sem áudio ainda processa vídeo
    rc, _ = applet("redimensionar.py", str(media / "sem-audio.mp4"),
                   "--largura", "160", "-o", str(work / "mudo-160.mp4"))
    check("vídeo sem áudio redimensiona",
          rc == 0 and stream(work / "mudo-160.mp4", "video").get("width") == 160)

    falhas = [n for n, ok, _ in RESULTS if not ok]
    print(f"\n{len(RESULTS) - len(falhas)}/{len(RESULTS)} testes de estabilidade passaram")
    if falhas:
        print("FALHAS:", "; ".join(falhas))
    return 1 if falhas else 0


if __name__ == "__main__":
    sys.exit(main())
