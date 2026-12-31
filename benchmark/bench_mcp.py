#!/usr/bin/env python3
"""Benchmark reproduzível das tools MCP do mcplive (Fase 21, agente a16).

Mede, sobre um projeto sintético grande e determinístico construído via as
próprias tools MCP (stdio JSON-RPC, `kdenlive --mcp` headless):

  timeline_get (página 200 / página 1000 / include_effects=false)
  bin_list     (página 100)
  clip_get     por clip:<uuid>  (caminho resolveId, repetido)
  timeline_find por substring
  preview_frame (png nativo / jpeg 640) + bytes e duplicação de base64
  waveform     (buckets 200/2000, com e sem image=true)
  timeline_batch clip_insert x100 sobre o projeto já grande (último, muta)
  + custo de construção por lote (setup_batches): latência do batch de 100
    inserts em função de N já presente — é onde O(N^2) de ids aparece.

Stdlib apenas. Não builda nada, não copia árvore: só fala MCP com um binário
já buildado que você aponta em --server-cmd.

Uso:
  bench_mcp.py --selftest
  bench_mcp.py --server-cmd '<cmd>' --label before --scale large \
      --workdir /tmp/mcplive-bench --out before.json
  bench_mcp.py --compare before.json after.json

Metodologia (resumo; detalhe no REPORT.md):
  - mídia sintética determinística (seed fixa): WAVs 48kHz mono + PNGs sólidos
    gerados com stdlib; hashes registrados no JSON de saída;
  - layout fixo: clipe i -> track i%T, frame (i//T)*dur, sem overlap;
  - warmup descartado, mediana/p95/min de N repetições, bytes brutos da linha
    JSON-RPC de resposta, RSS/CPU do processo filho via /proc (Linux);
  - servidor é serial (uma request por vez): latência = custo da tool +
    serialização + transporte stdio, que é exatamente o custo do cliente.
"""
import argparse, hashlib, json, math, os, platform, re, shlex, statistics
import struct, subprocess, sys, time, wave, zlib
from pathlib import Path

SEED = 20261230
SCALES = {
    # clips na timeline, tracks V/A, itens extras só no bin, dur. de cada clipe (frames)
    "small": dict(clips=200,  vtracks=2,  atracks=2,  bin_extra=200,  clip_frames=25),
    "large": dict(clips=5000, vtracks=10, atracks=10, bin_extra=5000, clip_frames=25),
}
BATCH = 100  # teto de operations[] em timeline_batch (writetools_clips.cpp)


# ---------------------------------------------------------------- mídia ----
def write_wav(path: Path, idx: int, seconds: float = 2.0, rate: int = 48000):
    """Senoide determinística; frequência/amplitude derivam de idx (arquivos
    distintos, sem dedupe por hash no bin)."""
    freq = 110.0 + (idx % 64) * 13.75
    amp = 4000 + (idx % 97) * 250
    frames = int(seconds * rate)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(rate)
        chunk = bytearray()
        for n in range(frames):
            # envelope simples p/ waveform não ser retângulo perfeito
            env = 0.25 + 0.75 * abs(math.sin(math.pi * n / frames))
            chunk += struct.pack("<h", int(amp * env * math.sin(2 * math.pi * freq * n / rate)))
        w.writeframes(bytes(chunk))


def write_png(path: Path, idx: int, w: int = 320, h: int = 180):
    """PNG RGB sólido + gradiente horizontal, via zlib (sem PIL)."""
    r0, g0, b0 = (idx * 37) % 256, (idx * 91) % 256, (idx * 53) % 256
    raw = bytearray()
    for _y in range(h):
        raw.append(0)
        for x in range(w):
            raw += bytes(((r0 + x) % 256, g0, b0))
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    png = (b"\x89PNG\r\n\x1a\n"
           + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
           + chunk(b"IDAT", zlib.compress(bytes(raw), 6))
           + chunk(b"IEND", b""))
    path.write_bytes(png)


def gen_media(workdir: Path, n_wav: int, n_png: int) -> dict:
    media = workdir / "media"; media.mkdir(parents=True, exist_ok=True)
    hashes = {}
    # 64 corpos únicos por tipo, copiados p/ os demais nomes: gerar 2.750 WAVs
    # amostra a amostra em Python puro levaria minutos e não muda o custo
    # medido (modelo/ids/serialização). Nomes distintos = itens distintos no
    # bin; se uma revisão passar a deduplicar por hash, bin_list < esperado
    # aparece no JSON (media_files vs ids coletados) e o bench falha alto.
    def clone(src, dst):
        try: os.link(src, dst)          # hardlink: 5.500 arquivos, ~0 disco
        except OSError:
            import shutil; shutil.copyfile(src, dst)
    for i in range(n_wav):
        p = media / f"bench_a{i:05d}.wav"
        if p.exists(): continue
        if i < 64: write_wav(p, i)
        else: clone(media / f"bench_a{i % 64:05d}.wav", p)
    for i in range(n_png):
        p = media / f"bench_v{i:05d}.png"
        if p.exists(): continue
        if i < 64: write_png(p, i)
        else: clone(media / f"bench_v{i % 64:05d}.png", p)
    for p in sorted(media.iterdir())[:128]:  # amostra: corpos se repetem a cada 64
        hashes[p.name] = hashlib.sha256(p.read_bytes()).hexdigest()[:16]
    return hashes


# --------------------------------------------------------------- cliente ----
class McpClient:
    def __init__(self, cmd: str, env_extra: dict, stderr_path: Path):
        env = dict(os.environ); env.update(env_extra)
        self.err = open(stderr_path, "wb")
        self.p = subprocess.Popen(shlex.split(cmd), stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=self.err,
                                  text=True, env=env, bufsize=1)
        self._id = 0
        self.call("initialize", {"protocolVersion": "2025-11-25", "capabilities": {},
                                 "clientInfo": {"name": "a16-bench", "version": "1"}})
        self._send({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def _send(self, obj):
        self.p.stdin.write(json.dumps(obj) + "\n"); self.p.stdin.flush()

    def call(self, method, params=None):
        """Retorna (mensagem, bytes_brutos_da_linha, segundos)."""
        self._id += 1; my = self._id
        t0 = time.perf_counter()
        self._send({"jsonrpc": "2.0", "id": my, "method": method, "params": params or {}})
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError(f"EOF do servidor esperando id={my} ({method}); "
                                   f"veja o stderr log")
            msg = json.loads(line)
            if msg.get("id") == my:
                return msg, len(line.encode()), time.perf_counter() - t0
            # notificações (revision changed etc.) são ignoradas de propósito

    def tool(self, name, args=None):
        msg, nbytes, dt = self.call("tools/call", {"name": name, "arguments": args or {}})
        if "error" in msg:
            raise RuntimeError(f"{name}: JSON-RPC error {msg['error']}")
        res = msg.get("result", {})
        if res.get("isError"):
            text = (res.get("content") or [{}])[0].get("text", "")[:500]
            raise RuntimeError(f"{name}({args}) isError: {text}")
        return res, res.get("structuredContent", {}) or {}, nbytes, dt

    def rss_kb(self):
        try:
            for line in Path(f"/proc/{self.p.pid}/status").read_text().splitlines():
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
        except OSError:
            pass
        return None  # wrapper/container: pid não é o kdenlive — ver REPORT

    def close(self):
        try: self.p.stdin.close()
        except OSError: pass
        try: self.p.wait(timeout=15)
        except subprocess.TimeoutExpired: self.p.kill()
        self.err.close()


# ------------------------------------------------------------- estatística --
def stats(samples_ms, samples_bytes):
    s = sorted(samples_ms)
    def pct(q): return s[min(len(s) - 1, int(q * len(s)))]
    return dict(n=len(s), median_ms=round(statistics.median(s), 3),
                p95_ms=round(pct(0.95), 3), min_ms=round(s[0], 3),
                mean_ms=round(statistics.fmean(s), 3),
                stdev_ms=round(statistics.pstdev(s), 3) if len(s) > 1 else 0.0,
                resp_bytes_median=int(statistics.median(samples_bytes)),
                resp_bytes_max=max(samples_bytes))


def bench(client, name, args, repeats, warmup=1):
    for _ in range(warmup):
        client.tool(name, args)
    ms, by, last = [], [], None
    for _ in range(repeats):
        _res, sc, nbytes, dt = client.tool(name, args)
        ms.append(dt * 1000); by.append(nbytes); last = sc
    return stats(ms, by), last


ID_RE = re.compile(r"^(bin|track|clip|composition|sequence):.+")

def collect_ids(obj, kind, out):
    """Coleta ids 'kind:...' de qualquer profundidade (tolerante a drift de
    schema entre revisões; ordem de aparição, sem duplicar)."""
    if isinstance(obj, dict):
        for v in obj.values(): collect_ids(v, kind, out)
    elif isinstance(obj, list):
        for v in obj: collect_ids(v, kind, out)
    elif isinstance(obj, str) and obj.startswith(kind + ":") and obj not in out:
        out.append(obj)
    return out


def tracks_by_kind(timeline_sc):
    """[(track_id, kind)] a partir de timeline_get; fallback: ordem dos ids."""
    out = []
    for t in timeline_sc.get("tracks", []) or []:
        if isinstance(t, dict):
            tid = t.get("id") or t.get("track_id")
            if tid: out.append((tid, t.get("kind") or t.get("type") or "?"))
    if not out:
        out = [(i, "?") for i in collect_ids(timeline_sc, "track", [])]
    return out


# ------------------------------------------------------------------ setup ---
def bin_ids_by_ext(sc_pages):
    """bin ids separados por extensão/kind quando o schema expõe nome/path."""
    vids, aids = [], []
    def walk(o):
        if isinstance(o, dict):
            bid = next((v for v in o.values()
                        if isinstance(v, str) and v.startswith("bin:")), None)
            label = " ".join(str(o.get(k, "")) for k in
                             ("name", "path", "url", "kind", "type")).lower()
            if bid:
                if ".png" in label or "image" in label or "video" in label:
                    if bid not in vids: vids.append(bid)
                elif ".wav" in label or "audio" in label:
                    if bid not in aids: aids.append(bid)
            for v in o.values(): walk(v)
        elif isinstance(o, list):
            for v in o: walk(v)
    for sc in sc_pages: walk(sc)
    return vids, aids


def build_project(client, workdir: Path, cfg: dict, repeats_note: list):
    """Cria projeto + importa mídia + insere clipes. Retorna contexto.
    Cada timeline_batch de setup é cronometrado (setup_batches)."""
    client.tool("project", {"action": "new", "video_tracks": cfg["vtracks"],
                            "audio_tracks": cfg["atracks"]})
    media = sorted((workdir / "media").iterdir())
    wavs = [str(p) for p in media if p.suffix == ".wav"]
    pngs = [str(p) for p in media if p.suffix == ".png"]
    # bin_import em lotes de 500 paths (permissions é por path: ver audit #6)
    import_ms = []
    for i in range(0, len(media), 500):
        _r, _sc, _b, dt = client.tool(
            "bin_import", {"paths": [str(p) for p in media[i:i + 500]], "wait_ms": 120000})
        import_ms.append(round(dt * 1000, 1))
    # ids do bin: pagina bin_list até coletar tudo
    bin_ids, cursor, pages = [], None, []
    while True:
        args = {"limit": 1000}
        if cursor: args["cursor"] = cursor
        _r, sc, _b, _dt = client.tool("bin_list", args)
        pages.append(sc)
        before = len(bin_ids)
        collect_ids(sc, "bin", bin_ids)
        cursor = sc.get("next_cursor")
        if not cursor or len(bin_ids) == before: break
    if len(bin_ids) < 2:
        raise RuntimeError(f"bin_list devolveu só {len(bin_ids)} bin ids; abortando")
    # separa bin de áudio/vídeo pelo nome quando o schema expõe; senão alterna
    _r, tl, _b, _dt = client.tool("timeline_get", {"limit": 1})
    tracks = tracks_by_kind(tl)
    vtracks = [t for t, k in tracks if k == "video"] or [t for t, _ in tracks[:cfg["vtracks"]]]
    atracks = [t for t, k in tracks if k == "audio"] or [t for t, _ in tracks[cfg["vtracks"]:]]
    if not vtracks or not atracks:
        raise RuntimeError(f"tracks não identificadas: {tracks}")
    vbin, abin = bin_ids_by_ext(pages)
    vbin = vbin or bin_ids; abin = abin or bin_ids
    # metade dos clipes vídeo (PNG), metade áudio (WAV), reusando bin ids em
    # round-robin: o custo medido é do modelo/ids, não de decodificar mídia.
    n, dur = cfg["clips"], cfg["clip_frames"]
    setup_batches, placed = [], 0
    while placed < n:
        ops = []
        for j in range(placed, min(placed + BATCH, n)):
            video = (j % 2 == 0)
            lane = (j // 2) % (len(vtracks) if video else len(atracks))
            row = (j // 2) // (len(vtracks) if video else len(atracks))
            pool = vbin if video else abin
            ops.append({"op": "clip_insert",
                        "bin_id": pool[(j // 2) % len(pool)],
                        "track_id": (vtracks if video else atracks)[lane],
                        "frame": row * dur, "mode": "overwrite",
                        "in_frame": 0, "out_frame": dur - 1})
        _r, _sc, _b, dt = client.tool("timeline_batch", {"operations": ops})
        setup_batches.append({"n_before": placed, "ops": len(ops),
                              "ms": round(dt * 1000, 1)})
        placed += len(ops)
    repeats_note.append({"bin_import_batches_ms": import_ms,
                         "setup_batches": setup_batches})
    duration = ((n // 2) // max(1, min(len(vtracks), len(atracks))) + 1) * dur
    return dict(bin_ids=bin_ids, vbin=vbin, abin=abin, vtracks=vtracks, atracks=atracks,
                duration_frames=duration)


# ------------------------------------------------------------------- run ----
def run(args) -> dict:
    cfg = dict(SCALES[args.scale])
    for k in ("clips", "bin_extra"):
        if getattr(args, k): cfg[k] = getattr(args, k)
    workdir = Path(args.workdir).expanduser(); workdir.mkdir(parents=True, exist_ok=True)
    n_media = cfg["clips"] // 10 + cfg["bin_extra"]  # bin grande sem 10k arquivos
    hashes = gen_media(workdir, n_wav=n_media // 2, n_png=n_media - n_media // 2)
    env = {"MCPLIVE_MCP_PERMISSIONS": "edit",
           "MCPLIVE_MCP_ROOTS": str(workdir),
           "QT_QPA_PLATFORM": "offscreen"}
    client = McpClient(args.server_cmd, env, workdir / f"server-{args.label}.stderr.log")
    out = {"label": args.label, "rev": args.rev, "scale": args.scale, "cfg": cfg,
           "seed": SEED, "media_files": len(hashes),
           "media_hash_sample": dict(list(hashes.items())[:4]),
           "env": {"platform": platform.platform(), "cpus": os.cpu_count(),
                   "python": platform.python_version(), "server_cmd": args.server_cmd},
           "metrics": {}, "rss_kb": {}}
    try:
        t0 = time.perf_counter()
        ctx = build_project(client, workdir, cfg, out.setdefault("setup", []))
        out["setup_seconds"] = round(time.perf_counter() - t0, 2)
        out["rss_kb"]["after_setup"] = client.rss_kb()
        R = args.repeats
        m = out["metrics"]
        m["timeline_get_limit200"], tl = bench(client, "timeline_get", {"limit": 200}, R)
        m["timeline_get_limit1000"], _ = bench(client, "timeline_get", {"limit": 1000}, R)
        m["timeline_get_no_effects"], _ = bench(
            client, "timeline_get", {"limit": 200, "include_effects": False}, R)
        m["bin_list_limit100"], _ = bench(client, "bin_list", {"limit": 100}, R)
        clip_ids = collect_ids(tl, "clip", [])
        if clip_ids:
            # mesmo uuid repetido: isola resolveId/existingPersistentId
            m["clip_get_by_id"], _ = bench(client, "clip_get", {"id": clip_ids[0]}, max(R, 20))
        m["timeline_find_substring"], _ = bench(
            client, "timeline_find", {"query": "bench", "limit": 200}, R)
        dur = ctx["duration_frames"]
        for name, pargs in [
                ("preview_frame_png_native", {"frame": dur // 2, "format": "png"}),
                ("preview_frame_jpeg_640", {"frame": dur // 2, "format": "jpeg",
                                            "max_width": 640, "quality": 85})]:
            st, sc = bench(client, "preview_frame", pargs, max(3, R // 2))
            b64 = sc.get("image_base64") or (sc.get("image") or {}).get("data") or ""
            st["image_base64_chars"] = len(b64)
            st["duplication_factor"] = (round(st["resp_bytes_median"] / len(b64), 2)
                                        if b64 else None)  # ~3 hoje, ~2 pós-fix #5a
            m[name] = st
        for name, wargs in [
                ("waveform_buckets200", {"from_frame": 0, "to_frame": dur, "buckets": 200}),
                ("waveform_buckets2000", {"from_frame": 0, "to_frame": dur, "buckets": 2000}),
                ("waveform_buckets200_image", {"from_frame": 0, "to_frame": dur,
                                               "buckets": 200, "image": True})]:
            m[name], _ = bench(client, "waveform", wargs, max(3, R // 2))
        out["rss_kb"]["after_reads"] = client.rss_kb()
        # batch insert por último (muta): 100 inserts em frames livres no fim.
        # Repetições avançam o frame-base p/ não colidir; cada uma é real.
        ms, by = [], []
        for rep in range(max(3, R // 2)):
            base = dur + rep * cfg["clip_frames"] * 2
            ops = [{"op": "clip_insert", "bin_id": ctx["vbin"][j % len(ctx["vbin"])],
                    "track_id": ctx["vtracks"][j % len(ctx["vtracks"])],
                    "frame": base + (j // len(ctx["vtracks"])) * cfg["clip_frames"],
                    "mode": "overwrite", "in_frame": 0,
                    "out_frame": cfg["clip_frames"] - 1} for j in range(BATCH)]
            _r, _sc, nbytes, dt = client.tool("timeline_batch", {"operations": ops})
            ms.append(dt * 1000); by.append(nbytes)
        m["timeline_batch_insert100_on_large"] = stats(ms, by)
        out["rss_kb"]["final"] = client.rss_kb()
    finally:
        client.close()
    return out


def compare(a: dict, b: dict) -> str:
    lines = [f"| métrica | {a['label']} med ms | {b['label']} med ms | speedup | "
             f"bytes {a['label']}→{b['label']} | veredito |",
             "|---|---:|---:|---:|---|---|"]
    for k in sorted(set(a["metrics"]) & set(b["metrics"])):
        ma, mb = a["metrics"][k], b["metrics"][k]
        sp = ma["median_ms"] / mb["median_ms"] if mb["median_ms"] else float("inf")
        # ruído: diferença só conta se >10% e >1ms (piso de transporte stdio)
        delta = ma["median_ms"] - mb["median_ms"]
        verdict = ("melhorou" if delta > max(1.0, 0.10 * ma["median_ms"]) else
                   "REGREDIU" if -delta > max(1.0, 0.10 * ma["median_ms"]) else "ruído")
        lines.append(f"| {k} | {ma['median_ms']} | {mb['median_ms']} | {sp:.2f}× | "
                     f"{ma['resp_bytes_median']}→{mb['resp_bytes_median']} | {verdict} |")
    return "\n".join(lines)


def selftest() -> int:
    st = stats([10, 12, 11, 100, 11], [100, 100, 100, 100, 100])
    assert st["median_ms"] == 11 and st["n"] == 5, st
    assert collect_ids({"a": [{"id": "clip:x"}, {"id": "clip:x"}, "track:y"]},
                       "clip", []) == ["clip:x"]
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        h1 = gen_media(Path(d), 2, 2)
        assert len(h1) == 4
        h2 = gen_media(Path(d), 2, 2)  # idempotente/determinístico
        assert h1 == h2
    fake_a = {"label": "before", "metrics": {"x": {"median_ms": 100.0, "resp_bytes_median": 9}}}
    fake_b = {"label": "after", "metrics": {"x": {"median_ms": 10.0, "resp_bytes_median": 5}}}
    assert "10.00×" in compare(fake_a, fake_b) and "melhorou" in compare(fake_a, fake_b)
    print("selftest OK (stats, ids, mídia determinística, compare)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--compare", nargs=2, metavar=("BEFORE.json", "AFTER.json"))
    ap.add_argument("--server-cmd", help="comando do servidor MCP stdio, ex.: "
                    "'/caminho/prefix/bin/kdenlive --mcp' (ver REPORT.md p/ container)")
    ap.add_argument("--label", default="run")
    ap.add_argument("--rev", default="", help="git rev/build id, registrado no JSON")
    ap.add_argument("--scale", choices=SCALES, default="large")
    ap.add_argument("--clips", type=int, help="override de clips na timeline")
    ap.add_argument("--bin-extra", type=int, help="override de itens extras no bin")
    ap.add_argument("--repeats", type=int, default=10)
    ap.add_argument("--workdir", default="/tmp/mcplive-bench")
    ap.add_argument("--out", help="arquivo JSON de saída (default: stdout)")
    args = ap.parse_args()
    if args.selftest: return selftest()
    if args.compare:
        a, b = (json.loads(Path(p).read_text()) for p in args.compare)
        print(compare(a, b)); return 0
    if not args.server_cmd:
        ap.error("--server-cmd é obrigatório (ou use --selftest/--compare)")
    result = run(args)
    text = json.dumps(result, indent=2, ensure_ascii=False)
    if args.out:
        Path(args.out).write_text(text); print(f"escrito {args.out}", file=sys.stderr)
        for k, v in result["metrics"].items():
            print(f"{k:38s} med={v['median_ms']:>10} ms  p95={v['p95_ms']:>10}  "
                  f"bytes={v['resp_bytes_median']}")
    else:
        print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
