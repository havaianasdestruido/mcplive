#!/usr/bin/env python3
"""Testes dos applets tipo A com mídia sintética gerada por ffmpeg.

Uso: python3 tests/run_tests.py [--keep]   (saídas em tests/output/)
"""
from __future__ import annotations

import json
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = Path(__file__).resolve().parent / "output"
MEDIA = OUT / "media"
RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    RESULTS.append((name, bool(cond), detail))
    print(f"{'PASS' if cond else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))


def run(cmd: list[str], expect: int = 0) -> subprocess.CompletedProcess:
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != expect:
        raise RuntimeError(f"exit {r.returncode} != {expect}: {' '.join(cmd)}\n"
                           f"{r.stdout[-800:]}\n{r.stderr[-800:]}")
    return r


def applet(name: str, *args: str, expect: int = 0) -> dict:
    r = run([sys.executable, str(ROOT / name), *args, "--json"], expect=expect)
    return json.loads(r.stdout)


def probe(path: Path) -> dict:
    r = run(["ffprobe", "-v", "error", "-show_format", "-show_streams",
             "-of", "json", str(path)])
    return json.loads(r.stdout)


def dur(path: Path) -> float:
    return float(probe(path)["format"]["duration"])


def stream(path: Path, kind: str) -> dict:
    return next(s for s in probe(path)["streams"] if s["codec_type"] == kind)


def gen_media() -> None:
    MEDIA.mkdir(parents=True, exist_ok=True)
    # base: 1280x720, 4s, tom 440Hz
    run(["ffmpeg", "-y", "-v", "error",
         "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=30:duration=4",
         "-f", "lavfi", "-i", "sine=frequency=440:duration=4",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
         "-shortest", str(MEDIA / "base.mp4")])
    # silêncio: tom 1s + silêncio 2s + tom 1s + silêncio 1s + tom 0.5s = 5.5s
    partes = []
    for i, (src, d) in enumerate([("sine=frequency=660", 1), ("anullsrc=r=48000", 2),
                                  ("sine=frequency=660", 1), ("anullsrc=r=48000", 1),
                                  ("sine=frequency=660", 0.5)]):
        p = MEDIA / f"parte{i}.wav"
        run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi",
             "-i", f"{src}:duration={d}" if "sine" in src else src,
             "-t", str(d), "-ar", "48000", "-ac", "1", str(p)])
        partes.append(p)
    lista = MEDIA / "lista.txt"
    lista.write_text("".join(f"file '{p.name}'\n" for p in partes))
    run(["ffmpeg", "-y", "-v", "error", "-f", "concat", "-safe", "0",
         "-i", str(lista), "-c", "copy", str(MEDIA / "fala.wav")])
    run(["ffmpeg", "-y", "-v", "error",
         "-f", "lavfi", "-i", "color=c=blue:size=640x360:rate=30:duration=5.5",
         "-i", str(MEDIA / "fala.wav"),
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
         "-shortest", str(MEDIA / "silencio.mp4")])
    # chroma: fundo verde puro + caixa vermelha no centro, 2s
    run(["ffmpeg", "-y", "-v", "error",
         "-f", "lavfi", "-i", "color=c=0x00FF00:size=320x240:rate=30:duration=2",
         "-f", "lavfi", "-i", "sine=frequency=440:duration=2",
         "-vf", "drawbox=x=110:y=70:w=100:h=100:color=red:t=fill",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
         "-shortest", str(MEDIA / "chroma.mp4")])
    # loudness: tom bem baixinho (-~34 LUFS)
    run(["ffmpeg", "-y", "-v", "error",
         "-f", "lavfi", "-i", "color=c=black:size=320x240:rate=30:duration=3",
         "-f", "lavfi", "-i", "sine=frequency=1000:duration=3",
         "-af", "volume=0.02",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
         "-shortest", str(MEDIA / "quieto.mp4")])


def alpha_media_canto(path: Path) -> float:
    """Média do canal alfa num canto 20x20 (fundo) do 1º frame: 0..255."""
    # WebM VP9 guarda o alfa à parte: só o decoder libvpx-vp9 o expõe
    # (o nativo reporta yuv420p). ProRes usa o decoder padrão.
    dec = ["-c:v", "libvpx-vp9"] if path.suffix == ".webm" else []
    r = run(["ffmpeg", "-v", "info", *dec, "-i", str(path), "-frames:v", "1",
             "-vf", "crop=20:20:0:0,alphaextract,format=gray,signalstats,"
                    "metadata=print:key=lavfi.signalstats.YAVG",
             "-f", "null", "-"])
    for line in (r.stderr + r.stdout).splitlines():
        if "YAVG=" in line:
            return float(line.rsplit("=", 1)[1])
    raise RuntimeError("YAVG não encontrado")


def main() -> int:
    if OUT.exists() and "--keep" not in sys.argv:
        shutil.rmtree(OUT)
    gen_media()
    trabalho = OUT / "trabalho"
    trabalho.mkdir(parents=True, exist_ok=True)

    # --help de todos + erro JSON
    for nome in ["cortar-silencio.py", "chroma-key.py", "normalizar-loudness.py",
                 "extrair-audio.py", "thumbnail.py", "velocidade.py",
                 "fade-lote.py", "redimensionar.py"]:
        r = run([sys.executable, str(ROOT / nome), "--help"])
        check(f"--help {nome}", "usage:" in r.stdout and "Exemplos:" in r.stdout)
    r = applet("velocidade.py", str(MEDIA / "nao-existe.mp4"), "--fator", "2",
               expect=1)
    check("erro vira JSON + exit 1", r["ok"] is False and "não encontrado" in r["error"])

    # 1. cortar silêncio: 5.5s -> ~2.98s (respiro 120ms)
    r = applet("cortar-silencio.py", str(MEDIA / "silencio.mp4"),
               "-o", str(trabalho / "sem-silencio.mp4"),
               "--limiar-db", "-40", "--tolerancia", "0.5", "--respiro-ms", "120")
    d = dur(trabalho / "sem-silencio.mp4")
    check("cortar-silencio duração", 2.6 < d < 3.4, f"{r['duracao_original_s']}s -> {d:.2f}s")
    check("cortar-silencio trechos", len(r["trechos_mantidos"]) == 3
          and r["silencios_detectados"] == 2, str(r["trechos_mantidos"]))

    # 2. chroma key: WebM VP9 alfa + MOV ProRes4444, canto transparente
    r = applet("chroma-key.py", str(MEDIA / "chroma.mp4"), "--formato", "ambos")
    # saídas padrão ficam ao lado da entrada (media/)
    webm = MEDIA / "chroma-transparente.webm"
    mov = MEDIA / "chroma-transparente.mov"
    tags = stream(webm, "video").get("tags", {})
    check("chroma webm alfa (alpha_mode=1)",
          tags.get("alpha_mode") == "1", f"tags={tags}")
    check("chroma mov ProRes4444 alfa",
          stream(mov, "video")["codec_name"] == "prores"
          and "yuva444" in stream(mov, "video")["pix_fmt"],
          stream(mov, "video")["pix_fmt"])
    a_webm, a_mov = alpha_media_canto(webm), alpha_media_canto(mov)
    check("chroma canto transparente (alfa~0)", a_webm < 10 and a_mov < 10,
          f"webm alfa={a_webm:.0f} mov alfa={a_mov:.0f} (0=transparente)")

    # 3. loudness: quieto -> -14 LUFS, medido de volta
    r = applet("normalizar-loudness.py", str(MEDIA / "quieto.mp4"),
               "-o", str(trabalho / "loud.mp4"), "--preset", "youtube")
    check("loudness ganho positivo", r["ganho_aplicado_db"] > 10,
          f"medido {r['medido']['integrado_lufs']} LUFS, ganho {r['ganho_aplicado_db']} dB")
    r2 = applet("normalizar-loudness.py", str(trabalho / "loud.mp4"),
                "-o", str(trabalho / "loud2.mp4"), "--alvo", "-14")
    check("loudness saída ~-14 LUFS",
          abs(r2["medido"]["integrado_lufs"] - (-14)) < 1.5,
          f"remedido {r2['medido']['integrado_lufs']} LUFS")

    # 4. extrair áudio: mp3 + cópia direta m4a
    r = applet("extrair-audio.py", str(MEDIA / "base.mp4"), "--formato", "mp3",
               "--bitrate", "128k", "-o", str(trabalho / "base.mp3"))
    check("extrair mp3", stream(trabalho / "base.mp3", "audio")["codec_name"] == "mp3"
          and abs(dur(trabalho / "base.mp3") - 4) < 0.3)
    r = applet("extrair-audio.py", str(MEDIA / "base.mp4"), "--formato", "m4a",
               "--copiar", "-o", str(trabalho / "base.m4a"))
    check("extrair m4a cópia direta", r["copiado_sem_reencode"] is True
          and stream(trabalho / "base.m4a", "audio")["codec_name"] == "aac")

    # 5. thumbnail: tempo, porcentagem, melhor
    for modo, extra in [("tempo", ["--tempo", "1.5"]),
                        ("porcentagem", ["--porcentagem", "25"]),
                        ("melhor", ["--melhor"])]:
        saida = trabalho / f"thumb-{modo}.jpg"
        r = applet("thumbnail.py", str(MEDIA / "base.mp4"), "-o", str(saida),
                   "--largura", "640", *extra)
        v = stream(saida, "video")
        check(f"thumbnail {modo}", saida.stat().st_size > 1000
              and v["width"] == 640 and v["height"] == 360,
              f"{v['width']}x{v['height']}, {saida.stat().st_size} bytes")

    # 6. velocidade: 2x metade, 0.5x dobro (só áudio)
    r = applet("velocidade.py", str(MEDIA / "base.mp4"), "--fator", "2",
               "-o", str(trabalho / "rapido.mp4"))
    check("velocidade 2x", abs(dur(trabalho / "rapido.mp4") - 2) < 0.25,
          f"4s -> {dur(trabalho / 'rapido.mp4'):.2f}s")
    r = applet("velocidade.py", str(trabalho / "base.mp3"), "--fator", "0.5",
               "-o", str(trabalho / "lento.mp3"))
    check("velocidade 0.5x áudio", abs(dur(trabalho / "lento.mp3") - 8) < 0.4,
          f"4s -> {dur(trabalho / 'lento.mp3'):.2f}s")

    # 7. fade em lote: pasta com 3 arquivos + 1 curto demais (falha parcial)
    lote_in, lote_out = trabalho / "lote-in", trabalho / "lote-out"
    lote_in.mkdir()
    for nome in ["a.mp4", "b.mp4"]:
        shutil.copy(MEDIA / "base.mp4", lote_in / nome)
    shutil.copy(trabalho / "base.mp3", lote_in / "c.mp3")
    run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi",
         "-i", "color=c=red:size=160x120:rate=30:duration=0.4",
         "-f", "lavfi", "-i", "sine=duration=0.4",
         "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
         "-shortest", str(lote_in / "curto.mp4")])
    r = applet("fade-lote.py", "--pasta", str(lote_in),
               "--saida-dir", str(lote_out),
               "--fade-in", "0.5", "--fade-out", "0.5", expect=1)
    check("fade-lote 3 ok + 1 falha parcial",
          r["sucessos"] == 3 and r["falhas"] == 1 and r["ok"] is False,
          f"{r['sucessos']}/{r['total']}")
    check("fade-lote saídas existem",
          all((lote_out / n).is_file() for n in ["a.mp4", "b.mp4", "c.mp3"]))

    # 8. redimensionar: largura, vertical preencher, quadrado barras
    r = applet("redimensionar.py", str(MEDIA / "base.mp4"), "--largura", "640",
               "-o", str(trabalho / "640.mp4"))
    check("redimensionar largura 640",
          r["final"] == {"largura": 640, "altura": 360}, str(r["final"]))
    r = applet("redimensionar.py", str(MEDIA / "base.mp4"),
               "--preset", "vertical-720x1280", "--modo", "preencher",
               "-o", str(trabalho / "vertical.mp4"))
    check("redimensionar vertical preencher",
          r["final"] == {"largura": 720, "altura": 1280}, str(r["final"]))
    r = applet("redimensionar.py", str(MEDIA / "base.mp4"),
               "--tamanho", "720x720", "--modo", "barras",
               "-o", str(trabalho / "quadrado.mp4"))
    check("redimensionar quadrado barras",
          r["final"] == {"largura": 720, "altura": 720}, str(r["final"]))

    # dry-run não cria arquivo
    alvo = trabalho / "dry.mp4"
    r = applet("velocidade.py", str(MEDIA / "base.mp4"), "--fator", "2",
               "-o", str(alvo), "--dry-run")
    check("dry-run não executa", r["dry_run"] is True and not alvo.exists())

    falhas = [n for n, ok, _ in RESULTS if not ok]
    print(f"\n{len(RESULTS) - len(falhas)}/{len(RESULTS)} testes passaram")
    return 1 if falhas else 0


if __name__ == "__main__":
    sys.exit(main())
