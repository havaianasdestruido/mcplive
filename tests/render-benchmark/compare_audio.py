#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Audio regression check for the render-benchmark test video.

Compares the first audio stream of a candidate render against a reference
render (any container ffmpeg can read: mp4/mkv/wav/m4a/...).  Only the
Python standard library plus the ``ffmpeg``/``ffprobe`` binaries are used;
there is no numpy/scipy dependency, so this runs in a bare CI image.

What is checked
---------------
* stream shape (ffprobe): sample rate and channel count must match exactly
  (unless explicitly allowed), duration must match within a tolerance;
* loudness (ffmpeg ``volumedetect`` on the original channels): the
  integrated level approximation ``mean_volume`` and ``max_volume`` must
  match within a dB tolerance.  ``mean_volume`` is not BS.1770 LUFS, it is
  a stable integrated-level proxy, which is all a regression gate needs;
* waveform (decoded to mono float32 at a common rate via ffmpeg):
  global RMS level, global Pearson correlation, and per-window
  (default 100 ms) RMS + correlation.  Windows catch local damage that a
  global average hides: a muted second, a shifted edit, a swapped track.

Silence handling: a window where both sides are below the activity floor
(default -60 dBFS RMS) counts as perfectly correlated and is excluded from
the "active window" statistics; a window where only one side is silent
counts as uncorrelated.  Digital silence reports ``mean_volume`` at the
volumedetect floor (-91 dB for 16-bit sources, ``-inf`` for float, the
latter reported as ``null`` in JSON and only matching another silence).

Exit codes
----------
0  all checks passed
1  regression: at least one check failed (details in the report)
2  usage / I/O / probe / decode error (no verdict was produced)

Usage
-----
    compare_audio.py REFERENCE CANDIDATE [--json report.json]
    compare_audio.py --reference ref.mp4 --candidate out.mp4 --format json

The default output is a human-readable text report on stdout.  ``--json
PATH`` additionally writes the machine-readable report to PATH (use ``-``
for stdout, which implies ``--format json``).  ``--format both`` prints the
text report followed by the JSON document.
"""

from __future__ import annotations

import argparse
import json
import math
import operator
import re
import shutil
import subprocess
import sys
from array import array
from pathlib import Path

EXIT_PASS = 0
EXIT_REGRESSION = 1
EXIT_ERROR = 2

SCHEMA = "mcplive.render-benchmark.audio-compare/1"


class CompareError(Exception):
    """Fatal problem: no verdict can be produced (exit 2)."""


# --------------------------------------------------------------------------
# ffmpeg / ffprobe helpers
# --------------------------------------------------------------------------

def run(cmd: list[str], what: str) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(cmd, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, check=False)
    except OSError as exc:  # binary missing / not executable
        raise CompareError(f"cannot run {what} ({cmd[0]}): {exc}") from exc


def probe(path: Path, ffprobe: str) -> dict:
    """Return shape info for the first audio stream, or {'has_audio': False}."""
    if not path.is_file():
        raise CompareError(f"file not found: {path}")
    proc = run([ffprobe, "-v", "error", "-select_streams", "a:0",
                "-show_streams", "-show_format", "-of", "json", str(path)],
               "ffprobe")
    if proc.returncode != 0:
        raise CompareError(
            f"ffprobe failed for {path}: "
            f"{proc.stderr.decode('utf-8', 'replace').strip()[:400]}")
    try:
        data = json.loads(proc.stdout.decode("utf-8", "replace"))
    except json.JSONDecodeError as exc:
        raise CompareError(f"ffprobe returned invalid JSON for {path}: {exc}") from exc

    streams = data.get("streams") or []
    fmt = data.get("format") or {}
    if not streams:
        return {"path": str(path), "has_audio": False,
                "format_duration_s": _to_float(fmt.get("duration"))}
    stream = streams[0]
    duration = _to_float(stream.get("duration"))
    if duration is None:
        duration = _to_float(fmt.get("duration"))
    return {
        "path": str(path),
        "has_audio": True,
        "codec": stream.get("codec_name"),
        "sample_rate": _to_int(stream.get("sample_rate")),
        "channels": _to_int(stream.get("channels")),
        "channel_layout": stream.get("channel_layout"),
        "duration_s": duration,
        "format_duration_s": _to_float(fmt.get("duration")),
    }


def _to_float(value) -> float | None:
    try:
        result = float(value)
    except (TypeError, ValueError):
        return None
    return result if math.isfinite(result) else None


def _to_int(value) -> int | None:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


_VOLUME_RE = {
    "mean_volume_db": re.compile(r"mean_volume:\s*(-?inf|-?[\d.]+)\s*dB"),
    "max_volume_db": re.compile(r"max_volume:\s*(-?inf|-?[\d.]+)\s*dB"),
    "histogram": re.compile(r"histogram_\ddb:\s*(\d+)"),
}


def volumedetect(path: Path, ffmpeg: str) -> dict:
    """Integrated level approximation via ffmpeg's volumedetect filter.

    Runs on the original channel layout (no downmix) so a channel-count
    change is not masked.  -inf (digital silence) becomes None.
    """
    proc = run([ffmpeg, "-nostdin", "-v", "info", "-i", str(path),
                "-map", "0:a:0", "-af", "volumedetect", "-f", "null", "-"],
               "ffmpeg volumedetect")
    if proc.returncode != 0:
        raise CompareError(
            f"ffmpeg volumedetect failed for {path}: "
            f"{proc.stderr.decode('utf-8', 'replace').strip()[-400:]}")
    text = proc.stderr.decode("utf-8", "replace")
    result: dict = {}
    for key in ("mean_volume_db", "max_volume_db"):
        match = _VOLUME_RE[key].search(text)
        if not match:
            raise CompareError(f"volumedetect output for {path} lacks {key}")
        value = float(match.group(1))
        result[key] = value if math.isfinite(value) else None
    return result


def decode_mono(path: Path, ffmpeg: str, sample_rate: int) -> array:
    """Decode first audio stream to mono float32 samples at a common rate.

    Both sides go through the identical resample/downmix, so correlation
    measures content, not container shape (shape is checked via ffprobe).
    The whole track is held in memory: fine for benchmark-length renders
    (5 s at 48 kHz mono float32 is under 1 MB).
    """
    proc = run([ffmpeg, "-nostdin", "-v", "error", "-i", str(path),
                "-map", "0:a:0", "-ac", "1", "-ar", str(sample_rate),
                "-f", "f32le", "-"], "ffmpeg decode")
    if proc.returncode != 0:
        raise CompareError(
            f"ffmpeg decode failed for {path}: "
            f"{proc.stderr.decode('utf-8', 'replace').strip()[:400]}")
    raw = proc.stdout
    raw = raw[: len(raw) - (len(raw) % 4)]
    samples = array("f")
    samples.frombytes(raw)
    if sys.byteorder == "big":  # f32le on a big-endian host
        samples.byteswap()
    return samples


# --------------------------------------------------------------------------
# Signal statistics (stdlib only)
# --------------------------------------------------------------------------

def dbfs(rms: float) -> float | None:
    """RMS amplitude -> dBFS; None for digital silence."""
    if rms <= 0.0:
        return None
    return 20.0 * math.log10(rms)


def _sum_sq(samples) -> float:
    # map/operator keeps the inner loop in C; a Python generator over every
    # sample would dominate the runtime on multi-second renders.
    return sum(map(operator.mul, samples, samples))


def rms_of(samples, start: int, end: int) -> float:
    n = end - start
    if n <= 0:
        return 0.0
    return math.sqrt(_sum_sq(samples[start:end]) / n)


def correlation(a, b, start: int, end: int,
                silence_rms: float) -> float:
    """Pearson correlation of a[start:end] vs b[start:end].

    Both silent -> 1.0 (identical silence); exactly one silent -> 0.0.
    A constant (DC) signal has zero variance: identical constants -> 1.0,
    different constants -> 0.0.
    """
    n = end - start
    if n <= 0:
        return 1.0
    seg_a, seg_b = a[start:end], b[start:end]
    sum_a, sum_b = sum(seg_a), sum(seg_b)
    sq_a, sq_b = _sum_sq(seg_a), _sum_sq(seg_b)
    mean_a, mean_b = sum_a / n, sum_b / n
    rms_a = math.sqrt(sq_a / n)
    rms_b = math.sqrt(sq_b / n)
    if rms_a < silence_rms and rms_b < silence_rms:
        return 1.0
    if rms_a < silence_rms or rms_b < silence_rms:
        return 0.0
    # One-pass variance/covariance in float64.  The relative epsilon keeps
    # a constant (DC) signal, whose true variance is 0, from acquiring a
    # spurious correlation out of rounding noise.
    var_a = sq_a - sum_a * mean_a
    var_b = sq_b - sum_b * mean_b
    if var_a <= 1e-12 * sq_a or var_b <= 1e-12 * sq_b:
        return 1.0 if (var_a <= 1e-12 * sq_a and var_b <= 1e-12 * sq_b
                       and abs(mean_a - mean_b) < silence_rms) else 0.0
    cov = sum(map(operator.mul, seg_a, seg_b)) - sum_a * mean_b
    return max(-1.0, min(1.0, cov / math.sqrt(var_a * var_b)))


def window_stats(ref: array, cand: array, sample_rate: int,
                 window_ms: int, silence_db: float) -> dict:
    """Per-window RMS/correlation over aligned windows.

    Windows cover the longer track; samples missing on the shorter side
    read as silence, so a truncated/extra tail shows up as bad windows
    in addition to the duration check.
    """
    window = max(1, round(sample_rate * window_ms / 1000.0))
    total = max(len(ref), len(cand))
    count = (total + window - 1) // window if total else 0
    silence_rms = 10.0 ** (silence_db / 20.0)

    # Zero-pad views without copying the whole arrays per window.
    def padded(samples: array, start: int, end: int) -> array:
        chunk = samples[start:end]
        if len(chunk) < end - start:
            chunk = chunk + array("f", bytes(4 * (end - start - len(chunk))))
        return chunk

    windows = []
    for index in range(count):
        start, end = index * window, min((index + 1) * window, total)
        ref_w = padded(ref, start, end)
        cand_w = padded(cand, start, end)
        rms_ref = rms_of(ref_w, 0, len(ref_w))
        rms_cand = rms_of(cand_w, 0, len(cand_w))
        windows.append({
            "index": index,
            "start_s": round(start / sample_rate, 6),
            "ref_rms_dbfs": _round(dbfs(rms_ref)),
            "candidate_rms_dbfs": _round(dbfs(rms_cand)),
            "rms_delta_db": _round(_db_delta(dbfs(rms_ref), dbfs(rms_cand))),
            "diff_rms_dbfs": _round(dbfs(math.sqrt(max(0.0,
                _sum_sq(ref_w) + _sum_sq(cand_w)
                - 2.0 * sum(map(operator.mul, ref_w, cand_w)))
                / max(1, len(ref_w))))),
            "correlation": round(correlation(
                ref_w, cand_w, 0, len(ref_w), silence_rms), 6),
            "active": rms_ref >= silence_rms or rms_cand >= silence_rms,
        })
    active = [w for w in windows if w["active"]]
    corrs = sorted(w["correlation"] for w in active)
    return {
        "window_ms": window_ms,
        "window_count": count,
        "active_window_count": len(active),
        "min_active_correlation": corrs[0] if corrs else None,
        "median_active_correlation": (
            corrs[len(corrs) // 2] if len(corrs) % 2
            else round((corrs[len(corrs) // 2 - 1] + corrs[len(corrs) // 2]) / 2, 6)
            if corrs else None),
        "mean_active_correlation": (
            round(sum(corrs) / len(corrs), 6) if corrs else None),
        "windows": windows,
    }


def _db_delta(ref_db: float | None, cand_db: float | None) -> float | None:
    """cand - ref in dB; None when either side is digital silence."""
    if ref_db is None or cand_db is None:
        return None
    return cand_db - ref_db


def _round(value: float | None, digits: int = 4) -> float | None:
    return round(value, digits) if value is not None else None


# --------------------------------------------------------------------------
# Comparison / checks
# --------------------------------------------------------------------------

def check(name: str, passed: bool | None, reference, candidate,
          delta, tolerance, message: str) -> dict:
    """One verdict line.  passed=None means skipped (does not fail)."""
    return {
        "name": name,
        "status": "skipped" if passed is None else ("pass" if passed else "fail"),
        "reference": reference,
        "candidate": candidate,
        "delta": delta,
        "tolerance": tolerance,
        "message": message,
    }


def db_check(name: str, ref_db, cand_db, tolerance_db: float,
             label: str) -> dict:
    if ref_db is None and cand_db is None:
        return check(name, True, None, None, None, tolerance_db,
                     f"{label}: both silent")
    if ref_db is None or cand_db is None:
        return check(name, False, ref_db, cand_db, None, tolerance_db,
                     f"{label}: one side is silent, the other is not")
    delta = cand_db - ref_db
    return check(name, abs(delta) <= tolerance_db,
                 _round(ref_db), _round(cand_db), _round(delta), tolerance_db,
                 f"{label}: delta {delta:+.2f} dB (tolerance ±{tolerance_db} dB)")


def compare(ref_path: Path, cand_path: Path, args) -> dict:
    ref_info = probe(ref_path, args.ffprobe)
    cand_info = probe(cand_path, args.ffprobe)
    checks: list[dict] = []

    if not ref_info["has_audio"] or not cand_info["has_audio"]:
        both_missing = not ref_info["has_audio"] and not cand_info["has_audio"]
        checks.append(check(
            "audio_stream_present", both_missing,
            ref_info["has_audio"], cand_info["has_audio"], None, None,
            "neither file has an audio stream" if both_missing else
            "audio stream missing on one side "
            f"(reference={ref_info['has_audio']}, "
            f"candidate={cand_info['has_audio']})"))
        return _report(ref_info, cand_info, checks, args)

    # --- stream shape -----------------------------------------------------
    for name, key, allow in (
            ("sample_rate", "sample_rate", args.allow_sample_rate_mismatch),
            ("channels", "channels", args.allow_channel_mismatch)):
        same = ref_info[key] == cand_info[key]
        checks.append(check(
            name, True if (same or allow) else False,
            ref_info[key], cand_info[key],
            (cand_info[key] - ref_info[key])
            if isinstance(ref_info[key], int) and isinstance(cand_info[key], int)
            else None,
            "exact" if not allow else "exact (mismatch allowed)",
            f"{key}: reference={ref_info[key]} candidate={cand_info[key]}"
            + (" (mismatch allowed by flag)" if allow and not same else "")))

    ref_dur, cand_dur = ref_info["duration_s"], cand_info["duration_s"]
    if ref_dur is None or cand_dur is None:
        checks.append(check("duration", None, ref_dur, cand_dur, None,
                            args.duration_tolerance,
                            "duration unknown from ffprobe; skipped "
                            "(decoded length still compared below)"))
    else:
        delta = cand_dur - ref_dur
        checks.append(check(
            "duration", abs(delta) <= args.duration_tolerance,
            _round(ref_dur, 6), _round(cand_dur, 6), _round(delta, 6),
            args.duration_tolerance,
            f"duration: reference={ref_dur:.3f}s candidate={cand_dur:.3f}s "
            f"delta={delta:+.3f}s (tolerance ±{args.duration_tolerance}s)"))

    # --- loudness (volumedetect, original channels) -----------------------
    ref_vol = volumedetect(ref_path, args.ffmpeg)
    cand_vol = volumedetect(cand_path, args.ffmpeg)
    ref_info.update(ref_vol)
    cand_info.update(cand_vol)
    checks.append(db_check("loudness_mean_volume",
                           ref_vol["mean_volume_db"], cand_vol["mean_volume_db"],
                           args.loudness_tolerance_db,
                           "integrated level (volumedetect mean_volume)"))
    checks.append(db_check("peak_max_volume",
                           ref_vol["max_volume_db"], cand_vol["max_volume_db"],
                           args.peak_tolerance_db,
                           "peak level (volumedetect max_volume)"))

    # --- waveform (mono decode at a common rate) --------------------------
    rate = args.decode_sample_rate
    ref_samples = decode_mono(ref_path, args.ffmpeg, rate)
    cand_samples = decode_mono(cand_path, args.ffmpeg, rate)
    silence_rms = 10.0 ** (args.silence_db / 20.0)

    ref_rms_db = dbfs(rms_of(ref_samples, 0, len(ref_samples)))
    cand_rms_db = dbfs(rms_of(cand_samples, 0, len(cand_samples)))
    checks.append(db_check("global_rms", ref_rms_db, cand_rms_db,
                           args.rms_tolerance_db,
                           "global RMS (mono decode)"))

    common = min(len(ref_samples), len(cand_samples))
    global_corr = correlation(ref_samples, cand_samples, 0, common,
                              silence_rms)
    checks.append(check(
        "global_correlation", global_corr >= args.min_correlation,
        None, round(global_corr, 6), None, args.min_correlation,
        f"global correlation over {common / rate:.3f}s of overlap: "
        f"{global_corr:.6f} (minimum {args.min_correlation})"))

    decoded = {
        "decode_sample_rate": rate,
        "reference_samples": len(ref_samples),
        "candidate_samples": len(cand_samples),
        "reference_duration_s": round(len(ref_samples) / rate, 6),
        "candidate_duration_s": round(len(cand_samples) / rate, 6),
        "reference_rms_dbfs": _round(ref_rms_db),
        "candidate_rms_dbfs": _round(cand_rms_db),
        "global_correlation": round(global_corr, 6),
        "max_abs_diff": _round(max(map(abs, map(
            operator.sub, ref_samples[:common], cand_samples[:common])),
            default=0.0), 6),
    }

    # --- per-window --------------------------------------------------------
    stats = window_stats(ref_samples, cand_samples, rate,
                         args.window_ms, args.silence_db)
    active = [w for w in stats["windows"] if w["active"]]
    bad_corr = [w for w in active
                if w["correlation"] < args.min_window_correlation]
    bad_rms = [w for w in active
               if w["rms_delta_db"] is None
               or abs(w["rms_delta_db"]) > args.window_rms_tolerance_db]
    n_active = len(active)
    for name, bad, limit, label in (
            ("window_correlation", bad_corr,
             args.max_bad_window_fraction,
             f"windows with correlation < {args.min_window_correlation}"),
            ("window_rms", bad_rms, args.max_bad_window_fraction,
             f"windows with |RMS delta| > {args.window_rms_tolerance_db} dB")):
        fraction = len(bad) / n_active if n_active else 0.0
        checks.append(check(
            name, fraction <= limit, n_active, len(bad),
            round(fraction, 6), limit,
            f"{label}: {len(bad)}/{n_active} active windows "
            f"({fraction:.1%}, allowed {limit:.1%})"
            + (f"; first bad at {bad[0]['start_s']:.3f}s" if bad else "")))
    stats["bad_correlation_windows"] = [w["index"] for w in bad_corr]
    stats["bad_rms_windows"] = [w["index"] for w in bad_rms]
    if not args.include_windows:
        stats.pop("windows")

    return _report(ref_info, cand_info, checks, args,
                   decoded=decoded, windows=stats)


def _report(ref_info, cand_info, checks, args, decoded=None, windows=None):
    failed = [c["name"] for c in checks if c["status"] == "fail"]
    report = {
        "schema": SCHEMA,
        "passed": not failed,
        "failed_checks": failed,
        "reference": ref_info,
        "candidate": cand_info,
        "tolerances": {
            "duration_s": args.duration_tolerance,
            "loudness_db": args.loudness_tolerance_db,
            "peak_db": args.peak_tolerance_db,
            "rms_db": args.rms_tolerance_db,
            "min_correlation": args.min_correlation,
            "window_ms": args.window_ms,
            "min_window_correlation": args.min_window_correlation,
            "window_rms_db": args.window_rms_tolerance_db,
            "max_bad_window_fraction": args.max_bad_window_fraction,
            "silence_dbfs": args.silence_db,
            "allow_sample_rate_mismatch": args.allow_sample_rate_mismatch,
            "allow_channel_mismatch": args.allow_channel_mismatch,
        },
        "checks": checks,
    }
    if decoded is not None:
        report["decoded"] = decoded
    if windows is not None:
        report["windows"] = windows
    return report


# --------------------------------------------------------------------------
# Output / CLI
# --------------------------------------------------------------------------

def format_text(report: dict) -> str:
    lines = [
        "Audio regression: " + ("PASS" if report["passed"] else "FAIL"),
        f"  reference: {report['reference']['path']}",
        f"  candidate: {report['candidate']['path']}",
    ]
    for entry in report["checks"]:
        mark = {"pass": "ok  ", "fail": "FAIL", "skipped": "skip"}[entry["status"]]
        lines.append(f"  [{mark}] {entry['name']}: {entry['message']}")
    windows = report.get("windows")
    if windows:
        lines.append(
            f"  windows: {windows['active_window_count']}/"
            f"{windows['window_count']} active "
            f"({windows['window_ms']} ms), correlation "
            f"min={windows['min_active_correlation']} "
            f"median={windows['median_active_correlation']} "
            f"mean={windows['mean_active_correlation']}")
    if report["failed_checks"]:
        lines.append("  failed: " + ", ".join(report["failed_checks"]))
    return "\n".join(lines)


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Compare candidate render audio against a reference "
                    "(stdlib + ffmpeg/ffprobe only). "
                    "Exit 0=pass, 1=regression, 2=error.")
    parser.add_argument("reference", nargs="?", help="reference media file")
    parser.add_argument("candidate", nargs="?", help="candidate media file")
    parser.add_argument("--reference", dest="reference_opt",
                        help="reference media file (alternative to positional)")
    parser.add_argument("--candidate", dest="candidate_opt",
                        help="candidate media file (alternative to positional)")
    parser.add_argument("--json", metavar="PATH",
                        help="also write JSON report to PATH ('-' = stdout, "
                             "implies --format json)")
    parser.add_argument("--format", choices=("text", "json", "both"),
                        default="text", help="stdout format (default: text)")
    parser.add_argument("--include-windows", action="store_true",
                        help="include every per-window row in the JSON report")
    parser.add_argument("--ffmpeg", default="ffmpeg", help="ffmpeg binary")
    parser.add_argument("--ffprobe", default="ffprobe", help="ffprobe binary")

    tol = parser.add_argument_group("tolerances")
    tol.add_argument("--duration-tolerance", type=float, default=0.10,
                     metavar="S", help="max |duration delta| (default 0.10)")
    tol.add_argument("--loudness-tolerance-db", type=float, default=1.0,
                     help="max |mean_volume delta| dB (default 1.0)")
    tol.add_argument("--peak-tolerance-db", type=float, default=1.5,
                     help="max |max_volume delta| dB (default 1.5)")
    tol.add_argument("--rms-tolerance-db", type=float, default=1.0,
                     help="max |global RMS delta| dB (default 1.0)")
    tol.add_argument("--min-correlation", type=float, default=0.98,
                     help="min global correlation (default 0.98)")
    tol.add_argument("--window-ms", type=int, default=100,
                     help="window length in ms (default 100)")
    tol.add_argument("--min-window-correlation", type=float, default=0.90,
                     help="per-window correlation floor (default 0.90)")
    tol.add_argument("--window-rms-tolerance-db", type=float, default=2.0,
                     help="per-window |RMS delta| ceiling dB (default 2.0)")
    tol.add_argument("--max-bad-window-fraction", type=float, default=0.05,
                     help="fraction of active windows allowed below the "
                          "window floors (default 0.05)")
    tol.add_argument("--silence-db", type=float, default=-60.0,
                     help="RMS floor dBFS below which a window is silent "
                          "(default -60)")
    tol.add_argument("--decode-sample-rate", type=int, default=48000,
                     help="common mono decode rate Hz (default 48000)")
    tol.add_argument("--allow-sample-rate-mismatch", action="store_true",
                     help="do not fail on sample-rate difference")
    tol.add_argument("--allow-channel-mismatch", action="store_true",
                     help="do not fail on channel-count difference")

    args = parser.parse_args(argv)
    args.reference = args.reference_opt or args.reference
    args.candidate = args.candidate_opt or args.candidate
    if not args.reference or not args.candidate:
        parser.error("reference and candidate are required "
                     "(positional or --reference/--candidate)")
    if args.window_ms <= 0 or args.decode_sample_rate <= 0:
        parser.error("--window-ms and --decode-sample-rate must be positive")
    if not 0.0 <= args.max_bad_window_fraction <= 1.0:
        parser.error("--max-bad-window-fraction must be within [0, 1]")
    for binary in (args.ffmpeg, args.ffprobe):
        if shutil.which(binary) is None and not Path(binary).is_file():
            parser.error(f"required binary not found: {binary}")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        report = compare(Path(args.reference), Path(args.candidate), args)
    except CompareError as exc:
        print(f"compare_audio: error: {exc}", file=sys.stderr)
        return EXIT_ERROR

    json_text = json.dumps(report, indent=2, ensure_ascii=False)
    if args.json and args.json != "-":
        try:
            Path(args.json).write_text(json_text + "\n", encoding="utf-8")
        except OSError as exc:
            print(f"compare_audio: error: cannot write {args.json}: {exc}",
                  file=sys.stderr)
            return EXIT_ERROR
    fmt = "json" if args.json == "-" else args.format
    if fmt in ("text", "both"):
        print(format_text(report))
    if fmt in ("json", "both"):
        print(json_text)
    return EXIT_PASS if report["passed"] else EXIT_REGRESSION


if __name__ == "__main__":
    sys.exit(main())
