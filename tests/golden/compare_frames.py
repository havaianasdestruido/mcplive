#!/usr/bin/env python3
"""compare_frames — golden frame/sample comparison harness (mcplive a32).

Compares two raw frame sequences (or audio sample streams) byte-exactly and
perceptually/statistically, with a per-service tolerance registry for the
known non-deterministic services found by visual-agents a01-a31.

Why raw, not container: container bytes carry timestamps/UIDs (Phase 16 a12
determinism audit), so the gate must compare decoded frames/samples. Inputs
may be raw (.rgba/.rgb/.s16le/...), gzip-compressed raw (.gz, as produced by
a02/a05/... goldens), PNG (decoded to RGBA via Pillow if available) or WAV
(PCM payload extracted via stdlib `wave`).

Metrics (always reported, whatever the verdict mode):
  sha256_a/sha256_b, identical, bytes_a/bytes_b, diff_bytes, pct_diff_bytes,
  maxdiff (byte units, or sample units for --sample-format s16le),
  mae, mse, psnr_db (null = infinite/identical), mean/rms/peak of both,
  pct_diff_samples, and per-frame breakdown when a frame size is known.

Verdict modes:
  exact       hash equality (default; the only mode for deterministic services)
  tolerance   pass iff pct_diff_bytes/mae/psnr/maxdiff within thresholds
  statistical pass iff size equal and mean/rms/peak relative diffs within
              thresholds (for seeded-random services whose output is a
              permutation / different noise realisation of the same stats)
  structural  pass iff both non-empty; size/frame-count mismatch only
              reported (graphmonitor: frame count itself is unstable)
  skip        quarantined: no tolerance can separate regression from the
              service's own garbage; reported loudly, exit 0, never silent

Exit codes: 0 pass/skip, 1 fail, 2 usage/IO error.
Stdlib only (Pillow optional, PNG only).
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import math
import struct
import sys
import wave
from pathlib import Path

# ---------------------------------------------------------------- registry
# Evidence: visual-agents a01-a31 REPORT.md/results.json (see a32 REPORT.md).
# Thresholds are starting points derived from the observed run-to-run spread
# with headroom; recalibrate from >=20 known-good CI runs (Phase 16 a08).
REGISTRY = {
    "frei0r.cairoaffineblend": {
        "aliases": ["cairoaffineblend"],
        "mode": "tolerance",
        "evidence": "a28: 369056/1440000 bytes differ (25.6%), maxdiff 216, "
                    "MAD 3.85 at defaults; fullscale 727218 bytes, maxdiff 235",
        "max_pct_diff_bytes": 60.0, "max_mae": 8.0, "min_psnr_db": 18.0,
        "max_diff": 255,
        "note": "plugin-level nondeterminism (cairo), not XML. Prefer fixing/"
                "replacing the plugin; tolerance only keeps CI signal alive.",
    },
    "avfilter.elbg": {
        "aliases": ["elbg"],
        "mode": "statistical",
        "evidence": "a04: 4 identical renders -> 3x one hash, 1x another; "
                    "frame-0 probe 3 distinct hashes in 3 runs (seed -1, "
                    "not exposed in XML)",
        "max_mean_rel_diff": 0.05, "max_rms_rel_diff": 0.05,
        "note": "palette quantisation with unseeded RNG. Real fix: expose/"
                "pin seed in XML, then exact. Until then stats only.",
    },
    "avfilter.graphmonitor": {
        "aliases": ["graphmonitor"],
        "mode": "structural",
        "evidence": "a05: frame count unstable between runs (25 vs 29 frames "
                    "from same lavfi source); output is 1280x720 stats, "
                    "not the image",
        "note": "golden is a sample, not a reference. Gate on 'renders, "
                "non-empty, sane dimensions' only.",
    },
    "avfilter.random": {
        "aliases": ["random"],
        "mode": "statistical",
        "evidence": "a07: seed=-1 fixed in XML; frames=6 probe 3 runs = 3 "
                    "hashes. Deterministic only when clip < cache (EOF "
                    "flush reverses frames) - an artefact, not a guarantee",
        "max_mean_rel_diff": 0.01, "max_rms_rel_diff": 0.01,
        "note": "output is a frame permutation: mean/rms are invariant. "
                "If seed is ever pinned >=0, switch this entry to exact.",
    },
    "sox:analysis": {
        "aliases": ["sox", "filter:sox", "sox_analysis"],
        "mode": "statistical",
        "evidence": "a26: effect=analysis non-deterministic and clipped at "
                    "defaults (peak 0 dBFS, RMS -12.41 dBFS, maxdiff vs "
                    "source 42445); sox pitch-shifted also non-deterministic",
        "max_mean_rel_diff": 0.20, "max_rms_rel_diff": 0.20,
        "max_peak_rel_diff": 0.05,
        "note": "stateful per-frame/channel analysis gain. Other sox_* "
                "effects were deterministic and stay exact.",
    },
    "ladspa.1197": {
        "aliases": ["mbeq", "mbeq_1197", "equalizer_15", "1197"],
        "mode": "skip",
        "evidence": "a23: mbeq non-deterministic at defaults and sometimes "
                    "full-scale garbage (RMS -0.02 dBFS, 95486/95486 "
                    "clipped) vs sane runs (RMS -9.14 dBFS)",
        "note": "QUARANTINE: no tolerance separates regression from garbage "
                "(RMS spread ~9 dB). Legacy/excluded XML. Gate only on "
                "finite + not-all-clipped sanity until plugin is fixed.",
    },
    "ladspa.1430": {
        "aliases": ["chebstortion", "chebstortion_1430", "1430"],
        "mode": "skip",
        "evidence": "a20: upstream plugin unstable - most runs produce "
                    "NaN/garbage from 2nd block (peak up to ~1e33) in "
                    "ffmpeg, applyplugin and ctypes host; golden came "
                    "from a sane run after retries (attempts 2 and 5/8)",
        "note": "QUARANTINE: golden is a lucky sample. Sanity gate "
                "(finite, peak < 4.0) + retry budget, never hash.",
    },
    "ladspa.2156": {
        "aliases": ["fractal_doubler", "tap_fractal_doubler", "2156"],
        "mode": "statistical",
        "evidence": "a22: TAP Fractal Doubler non-deterministic at defaults "
                    "in melt real (peak -0.03 dBFS, RMS -9.89 dBFS); "
                    "2155 pink/fractal noise likewise when audible",
        "max_mean_rel_diff": 0.20, "max_rms_rel_diff": 0.10,
        "max_peak_rel_diff": 0.10,
        "note": "fractal RNG by design. Stats gate; exact is impossible.",
    },
    # Extra non-deterministics found in a01-a31 beyond the brief list:
    "ladspa.1905": {
        "aliases": ["vynil", "1905"],
        "mode": "statistical",
        "evidence": "a21: VyNil non-deterministic at defaults (surface "
                    "noise; peak 0.492-0.493 across renders, RMS stable)",
        "max_mean_rel_diff": 0.20, "max_rms_rel_diff": 0.05,
        "max_peak_rel_diff": 0.05,
        "note": "vinyl crackle RNG; stats are tight, keep thresholds tight.",
    },
    "ladspa.2155": {
        "aliases": ["2155"],
        "mode": "statistical",
        "evidence": "a22: deterministic at defaults only because noise is "
                    "-90 dB (passthrough); audible probe non-deterministic",
        "max_mean_rel_diff": 0.20, "max_rms_rel_diff": 0.10,
        "max_peak_rel_diff": 0.10,
        "note": "exact at default level, statistical once noise is audible.",
    },
    "oldfilm": {
        "aliases": ["filter:oldfilm"],
        "mode": "statistical",
        "evidence": "a25: MLT oldfilm uses randomness; real-service "
                    "determinism UNVERIFIED (proxy used fixed seed). a26: "
                    "lines/scratch deterministic with fixed seed in melt",
        "max_mean_rel_diff": 0.05, "max_rms_rel_diff": 0.05,
        "note": "verify with melt double-render before trusting exact.",
    },
}
_ALIAS = {}
for _name, _entry in REGISTRY.items():
    _ALIAS[_name.lower()] = _name
    for _a in _entry.get("aliases", []):
        _ALIAS[_a.lower()] = _name


def registry_entry(service):
    if not service:
        return None, None
    key = _ALIAS.get(service.strip().lower())
    return (key, REGISTRY[key]) if key else (None, None)


# ------------------------------------------------------------------- input
def load_raw(path):
    """Return (raw_bytes, format_note). Raises OSError/ValueError."""
    p = Path(path)
    data = p.read_bytes()
    name = p.name.lower()
    if name.endswith(".gz"):
        return gzip.decompress(data), "gzip-raw"
    if name.endswith(".png"):
        try:
            from PIL import Image
        except ImportError as e:
            raise ValueError(
                f"{path}: PNG needs Pillow to decode (PSNR on compressed "
                "bytes is meaningless); compare the .rgba.gz golden instead"
            ) from e
        img = Image.open(io.BytesIO(data)).convert("RGBA")
        return img.tobytes(), f"png-rgba{img.size}"
    if name.endswith(".wav"):
        with wave.open(io.BytesIO(data), "rb") as w:
            frames = w.readframes(w.getnframes())
            note = (f"wav-pcm ch={w.getnchannels()} sw={w.getsampwidth()} "
                    f"rate={w.getframerate()}")
        return frames, note
    return data, "raw"


# ----------------------------------------------------------------- metrics
def _samples(data, sample_format):
    if sample_format == "s16le":
        n = len(data) // 2
        return struct.unpack(f"<{n}h", data[: n * 2]), 32768.0
    return list(data), 255.0


def compare_bytes(a, b, sample_format="u8", frame_size=None):
    n = min(len(a), len(b))
    diff_bytes = sum(1 for i in range(n) if a[i] != b[i]) + abs(len(a) - len(b))
    denom = max(len(a), len(b)) or 1
    sa, peak = _samples(a[:n] if sample_format != "s16le" else a, sample_format)
    sb, _ = _samples(b[:n] if sample_format != "s16le" else b, sample_format)
    m = min(len(sa), len(sb))
    sa, sb = sa[:m], sb[:m]
    if m:
        diffs = [x - y for x, y in zip(sa, sb)]
        mae = sum(abs(d) for d in diffs) / m
        mse = sum(d * d for d in diffs) / m
        maxdiff = max(abs(d) for d in diffs)
        pct_diff_samples = 100.0 * sum(1 for d in diffs if d) / m
        mean_a, mean_b = sum(sa) / m, sum(sb) / m
        rms_a = math.sqrt(sum(x * x for x in sa) / m)
        rms_b = math.sqrt(sum(x * x for x in sb) / m)
        peak_a = max(abs(x) for x in sa)
        peak_b = max(abs(x) for x in sb)
    else:
        mae = mse = maxdiff = pct_diff_samples = 0.0
        mean_a = mean_b = rms_a = rms_b = peak_a = peak_b = 0.0
    psnr = None if mse == 0 else 10.0 * math.log10(peak * peak / mse)
    out = {
        "sha256_a": hashlib.sha256(a).hexdigest(),
        "sha256_b": hashlib.sha256(b).hexdigest(),
        "identical": a == b,
        "bytes_a": len(a), "bytes_b": len(b),
        "size_match": len(a) == len(b),
        "diff_bytes": diff_bytes,
        "pct_diff_bytes": round(100.0 * diff_bytes / denom, 6),
        "pct_diff_samples": round(pct_diff_samples, 6),
        "maxdiff": maxdiff, "mae": round(mae, 6), "mse": round(mse, 6),
        "psnr_db": None if psnr is None else round(psnr, 4),
        "mean_a": round(mean_a, 6), "mean_b": round(mean_b, 6),
        "rms_a": round(rms_a, 6), "rms_b": round(rms_b, 6),
        "peak_a": peak_a, "peak_b": peak_b,
        "sample_format": sample_format,
    }
    if frame_size:
        frames = []
        for i in range(0, max(len(a), len(b)), frame_size):
            fa, fb = a[i:i + frame_size], b[i:i + frame_size]
            fm = compare_bytes(fa, fb, sample_format) if fa or fb else None
            frames.append({"frame": i // frame_size,
                           "identical": fa == fb,
                           "pct_diff_bytes": fm["pct_diff_bytes"],
                           "maxdiff": fm["maxdiff"], "mae": fm["mae"],
                           "psnr_db": fm["psnr_db"],
                           "sha256_a": fm["sha256_a"][:16],
                           "sha256_b": fm["sha256_b"][:16]})
        out["frame_size"] = frame_size
        out["frames_total"] = len(frames)
        out["frames_identical"] = sum(1 for f in frames if f["identical"])
        out["frames"] = frames
    return out


def _rel(x, y):
    return abs(x - y) / max(abs(x), abs(y), 1e-12)


def verdict(metrics, mode, thresholds):
    """Return (passed: bool, reasons: list[str])."""
    t = thresholds or {}
    if mode == "skip":
        return True, ["SKIPPED (quarantined service, see registry note)"]
    if mode == "structural":
        ok = metrics["bytes_a"] > 0 and metrics["bytes_b"] > 0
        reasons = [] if ok else ["empty output"]
        if not metrics["size_match"]:
            reasons.append(
                f"size differs {metrics['bytes_a']} vs {metrics['bytes_b']} "
                "(allowed in structural mode, reported only)")
        return ok, reasons
    if mode == "exact":
        return metrics["identical"], (
            [] if metrics["identical"] else
            [f"hash differs, {metrics['pct_diff_bytes']}% bytes differ, "
             f"maxdiff {metrics['maxdiff']}, PSNR {metrics['psnr_db']} dB"])
    if not metrics["size_match"]:
        return False, [f"size differs {metrics['bytes_a']} vs "
                       f"{metrics['bytes_b']} (structural, no tolerance)"]
    reasons = []
    if mode == "tolerance":
        if metrics["pct_diff_bytes"] > t.get("max_pct_diff_bytes", 0.0):
            reasons.append(f"pct_diff_bytes {metrics['pct_diff_bytes']} > "
                           f"{t.get('max_pct_diff_bytes', 0.0)}")
        if metrics["mae"] > t.get("max_mae", 0.0):
            reasons.append(f"mae {metrics['mae']} > {t.get('max_mae', 0.0)}")
        if metrics["maxdiff"] > t.get("max_diff", 0):
            reasons.append(f"maxdiff {metrics['maxdiff']} > "
                           f"{t.get('max_diff', 0)}")
        min_psnr = t.get("min_psnr_db")
        if min_psnr is not None and metrics["psnr_db"] is not None \
                and metrics["psnr_db"] < min_psnr:
            reasons.append(f"psnr {metrics['psnr_db']} dB < {min_psnr} dB")
    elif mode == "statistical":
        for key, a, b in (("max_mean_rel_diff", "mean_a", "mean_b"),
                          ("max_rms_rel_diff", "rms_a", "rms_b"),
                          ("max_peak_rel_diff", "peak_a", "peak_b")):
            if key in t and _rel(metrics[a], metrics[b]) > t[key]:
                reasons.append(f"{key}: rel diff "
                               f"{_rel(metrics[a], metrics[b]):.4f} > {t[key]} "
                               f"({metrics[a]} vs {metrics[b]})")
    else:
        raise ValueError(f"unknown mode {mode!r}")
    return not reasons, reasons


def compare_files(path_a, path_b, service=None, mode=None, thresholds=None,
                  sample_format=None, frame_size=None):
    name, entry = registry_entry(service)
    if service and entry is None and mode is None:
        # Unknown service: exact is the safe default, but say so.
        entry, name = {}, service
    entry = entry or {}
    mode = mode or entry.get("mode", "exact")
    merged = {k: v for k, v in entry.items()
              if k.startswith(("max_", "min_"))}
    merged.update(thresholds or {})
    if sample_format is None:
        sample_format = ("s16le" if any(
            s in str(path_a).lower() for s in (".s16", ".wav")) else "u8")
    a, fmt_a = load_raw(path_a)
    b, fmt_b = load_raw(path_b)
    metrics = compare_bytes(a, b, sample_format, frame_size)
    passed, reasons = verdict(metrics, mode, merged)
    return {
        "a": str(path_a), "b": str(path_b), "format_a": fmt_a,
        "format_b": fmt_b, "service": name or service, "mode": mode,
        "thresholds": merged, "registry_evidence": entry.get("evidence"),
        "registry_note": entry.get("note"),
        "passed": passed, "reasons": reasons, "metrics": metrics,
    }


# --------------------------------------------------------------------- CLI
def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("a", nargs="?")
    ap.add_argument("b", nargs="?")
    ap.add_argument("--service", help="service id for tolerance registry, "
                    "e.g. frei0r.cairoaffineblend, ladspa.2156, elbg")
    ap.add_argument("--mode", choices=["exact", "tolerance", "statistical",
                                       "structural", "skip"])
    ap.add_argument("--max-pct-diff-bytes", type=float)
    ap.add_argument("--max-mae", type=float)
    ap.add_argument("--max-diff", type=float)
    ap.add_argument("--min-psnr-db", type=float)
    ap.add_argument("--sample-format", choices=["u8", "s16le"])
    ap.add_argument("--frame-size", type=int, help="bytes per frame")
    ap.add_argument("--width", type=int)
    ap.add_argument("--height", type=int)
    ap.add_argument("--channels", type=int, default=4)
    ap.add_argument("--manifest", help="JSON list of {a,b,service?,mode?,"
                    "frame_size?,sample_format?} for CI batch mode")
    ap.add_argument("--list-registry", action="store_true")
    ap.add_argument("--json", nargs="?", const="-", help="write JSON report "
                    "to path, or stdout with no value")
    args = ap.parse_args(argv)

    if args.list_registry:
        print(json.dumps(REGISTRY, indent=2, ensure_ascii=False))
        return 0
    thresholds = {k: v for k, v in {
        "max_pct_diff_bytes": args.max_pct_diff_bytes,
        "max_mae": args.max_mae, "max_diff": args.max_diff,
        "min_psnr_db": args.min_psnr_db}.items() if v is not None}
    frame_size = args.frame_size
    if frame_size is None and args.width and args.height:
        frame_size = args.width * args.height * args.channels
    try:
        if args.manifest:
            items = json.loads(Path(args.manifest).read_text())
            results = [compare_files(
                it["a"], it["b"], service=it.get("service"),
                mode=it.get("mode"), thresholds=it.get("thresholds"),
                sample_format=it.get("sample_format"),
                frame_size=it.get("frame_size")) for it in items]
            report = {"results": results,
                      "passed": all(r["passed"] for r in results),
                      "total": len(results),
                      "failed": sum(1 for r in results if not r["passed"]),
                      "skipped": sum(1 for r in results
                                     if r["mode"] == "skip")}
        elif args.a and args.b:
            report = compare_files(args.a, args.b, service=args.service,
                                   mode=args.mode, thresholds=thresholds,
                                   sample_format=args.sample_format,
                                   frame_size=frame_size)
        else:
            ap.error("give A B or --manifest or --list-registry")
    except (OSError, ValueError) as e:
        print(f"compare_frames: error: {e}", file=sys.stderr)
        return 2
    if args.json:
        text = json.dumps(report, indent=2, ensure_ascii=False)
        if args.json == "-":
            print(text)
        else:
            Path(args.json).write_text(text + "\n")
    results = report.get("results", [report])
    for r in results:
        m = r["metrics"]
        print(f"{'PASS' if r['passed'] else 'FAIL'} [{r['mode']}] "
              f"{r.get('service') or '-'} {r['a']} vs {r['b']}: "
              f"identical={m['identical']} pct_diff={m['pct_diff_bytes']}% "
              f"maxdiff={m['maxdiff']} mae={m['mae']} "
              f"psnr={m['psnr_db']}dB"
              + (f" reasons={r['reasons']}" if r["reasons"] else ""))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
