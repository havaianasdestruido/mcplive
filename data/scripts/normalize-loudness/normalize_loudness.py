#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 MCPLive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Measure integrated loudness (LUFS) with FFmpeg ``loudnorm`` and emit a plan.

Phase 18 (in-editor Python scripts): this script never edits a project by
itself. It measures each input, computes the gain needed to hit a target
loudness without breaching a true-peak ceiling, and writes a JSON *plan*
that the editor runner / MCP layer can preview (dry-run) and then apply as
ordinary, undoable volume changes. Optionally (``--apply-dir``) it also
renders normalized copies with a second, linear ``loudnorm`` pass, which is
handy outside the editor and for verifying the plan.

Examples:
    # Plan for two files, YouTube/Reels target (-14 LUFS, -1 dBTP)
    normalize_loudness.py voice.wav music.mp3 --plan-out plan.json

    # Clips coming from the timeline (ids preserved in the plan)
    normalize_loudness.py --input-json clips.json --preset podcast

    # Also render normalized copies next to the plan
    normalize_loudness.py voice.wav --apply-dir normalized/

Exit codes: 0 = every input planned, 2 = bad usage/input,
3 = ffmpeg missing/failed for every input, 4 = some inputs failed
(the plan still contains the ones that succeeded, plus ``errors``).
"""

from __future__ import annotations

import argparse
import json
import math
import shutil
import subprocess
import sys
from pathlib import Path

PRESETS = {
    # name: (target_lufs, true_peak_dbtp, lra_lu)
    "youtube": (-14.0, -1.0, 11.0),
    "reels": (-14.0, -1.0, 11.0),
    "tiktok": (-14.0, -1.0, 11.0),
    "podcast": (-16.0, -1.0, 11.0),
    "streaming": (-14.0, -1.0, 11.0),
    "broadcast": (-23.0, -1.0, 20.0),  # EBU R128
}

# loudnorm's own accepted ranges (ffmpeg -h filter=loudnorm).
I_RANGE = (-70.0, -5.0)
TP_RANGE = (-9.0, 0.0)
LRA_RANGE = (1.0, 50.0)


def _finite(value: object) -> float | None:
    try:
        number = float(value)  # type: ignore[arg-type]
    except (TypeError, ValueError):
        return None
    return number if math.isfinite(number) else None


def measure(ffmpeg: str, source: str, *, target_lufs: float, true_peak: float,
            lra: float, dual_mono: bool, start: float | None,
            duration: float | None, timeout: float) -> dict:
    """First loudnorm pass. Returns the parsed measurement dict.

    Raises RuntimeError with a teaching message on any failure.
    """
    filt = (f"loudnorm=I={target_lufs}:TP={true_peak}:LRA={lra}"
            f":dual_mono={'true' if dual_mono else 'false'}:print_format=json")
    cmd = [ffmpeg, "-hide_banner", "-nostats"]
    if start:
        cmd += ["-ss", f"{start:.3f}"]
    cmd += ["-i", source]
    if duration:
        cmd += ["-t", f"{duration:.3f}"]
    cmd += ["-vn", "-af", filt, "-f", "null", "-"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except FileNotFoundError:
        raise RuntimeError(
            f"ffmpeg not found ({ffmpeg!r}); loudness measurement needs ffmpeg "
            "with the loudnorm filter. Install ffmpeg or pass --ffmpeg PATH.")
    except subprocess.TimeoutExpired:
        raise RuntimeError(
            f"ffmpeg loudness analysis timed out after {timeout:g}s for {source}. "
            "Try a shorter clip or raise --timeout.")
    stderr = proc.stderr or ""
    start_idx, end_idx = stderr.rfind("{"), stderr.rfind("}")
    if proc.returncode != 0 or start_idx < 0 or end_idx <= start_idx:
        tail = stderr.strip().splitlines()[-1] if stderr.strip() else "no output"
        raise RuntimeError(
            f"could not measure loudness of {source} (no audio stream, or ffmpeg "
            f"failed: {tail}). Check the clip has audio.")
    try:
        raw = json.loads(stderr[start_idx:end_idx + 1])
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"unparsable loudnorm output for {source}: {exc}")
    measured = {
        "integrated_lufs": _finite(raw.get("input_i")),
        "true_peak_dbtp": _finite(raw.get("input_tp")),
        "lra_lu": _finite(raw.get("input_lra")),
        "threshold_lufs": _finite(raw.get("input_thresh")),
        "target_offset_lu": _finite(raw.get("target_offset")),
        # Raw strings kept verbatim: the second (linear) loudnorm pass wants
        # exactly these as measured_* arguments.
        "_raw": {k: raw.get(k) for k in
                 ("input_i", "input_tp", "input_lra", "input_thresh", "target_offset")},
    }
    if measured["integrated_lufs"] is None:
        raise RuntimeError(
            f"loudness of {source} is not measurable (silence or near-silence, "
            f"input_i={raw.get('input_i')!r}). Set its volume manually instead.")
    return measured


def plan_item(item: dict, measured: dict, *, target_lufs: float, true_peak: float,
              max_gain_db: float, min_gain_db: float) -> dict:
    """Turn one measurement into one plan operation (pure, unit-testable)."""
    integrated = measured["integrated_lufs"]
    peak = measured["true_peak_dbtp"]
    wanted = target_lufs - integrated
    warnings: list[str] = []

    gain = wanted
    # True-peak ceiling: never plan a gain that pushes peaks past it.
    if peak is not None and peak + gain > true_peak:
        gain = true_peak - peak
        warnings.append(
            f"gain limited by true-peak ceiling: {wanted:+.2f} dB wanted, "
            f"{gain:+.2f} dB planned so peaks stay <= {true_peak:g} dBTP; "
            "the result will sit below target (use a limiter/compressor, or "
            "accept dynamic loudnorm, to get closer).")
    if gain > max_gain_db:
        gain = max_gain_db
        warnings.append(f"gain clamped to --max-gain-db ({max_gain_db:g} dB); "
                        "source is very quiet, check for a wrong/empty track.")
    if gain < min_gain_db:
        gain = min_gain_db
        warnings.append(f"gain clamped to --min-gain-db ({min_gain_db:g} dB).")

    # Linear (single constant gain, dynamics untouched) is possible exactly
    # when the ceiling did not bite; otherwise loudnorm would go dynamic.
    linear = abs(gain - wanted) < 0.01
    op = {
        "type": "set_volume_db",
        "mode": "relative_gain",
        "gain_db": round(gain, 2),
        "linear": linear,
        "source": item["source"],
        "measured": {k: measured[k] for k in
                     ("integrated_lufs", "true_peak_dbtp", "lra_lu", "threshold_lufs")},
        "predicted": {
            "integrated_lufs": round(integrated + gain, 2),
            "true_peak_dbtp": None if peak is None else round(peak + gain, 2),
        },
        "warnings": warnings,
    }
    for key in ("clip_id", "track_id", "name", "start_seconds", "duration_seconds"):
        if item.get(key) is not None:
            op[key] = item[key]
    return op


def render_normalized(ffmpeg: str, item: dict, measured: dict, out_dir: Path, *,
                      target_lufs: float, true_peak: float, lra: float,
                      dual_mono: bool, timeout: float) -> str:
    """Second loudnorm pass (linear when possible) into ``out_dir``."""
    raw = measured["_raw"]
    filt = (f"loudnorm=I={target_lufs}:TP={true_peak}:LRA={lra}"
            f":measured_I={raw['input_i']}:measured_TP={raw['input_tp']}"
            f":measured_LRA={raw['input_lra']}:measured_thresh={raw['input_thresh']}"
            f":offset={raw['target_offset']}:linear=true"
            f":dual_mono={'true' if dual_mono else 'false'}")
    src = Path(item["source"])
    out = out_dir / f"{src.stem}.normalized{src.suffix or '.wav'}"
    cmd = [ffmpeg, "-hide_banner", "-nostats", "-y"]
    if item.get("start_seconds"):
        cmd += ["-ss", f"{float(item['start_seconds']):.3f}"]
    cmd += ["-i", item["source"]]
    if item.get("duration_seconds"):
        cmd += ["-t", f"{float(item['duration_seconds']):.3f}"]
    # Keep video untouched when present; normalize only the audio.
    cmd += ["-c:v", "copy", "-af", filt, "-ar", "48000", str(out)]
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if proc.returncode != 0:
        tail = (proc.stderr or "").strip().splitlines()
        raise RuntimeError(f"render failed for {item['source']}: "
                           f"{tail[-1] if tail else 'ffmpeg error'}")
    return str(out)


def load_items(args: argparse.Namespace) -> list[dict]:
    items: list[dict] = [{"source": s} for s in args.inputs]
    if args.input_json:
        try:
            data = json.loads(Path(args.input_json).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            raise SystemExit(f"error: cannot read --input-json {args.input_json}: {exc}")
        clips = data.get("clips", data) if isinstance(data, dict) else data
        if not isinstance(clips, list):
            raise SystemExit("error: --input-json must be a list or {\"clips\": [...]}")
        for clip in clips:
            if not isinstance(clip, dict) or not clip.get("source"):
                raise SystemExit(f"error: each clip needs a \"source\": {clip!r}")
            items.append({k: clip[k] for k in
                          ("source", "clip_id", "track_id", "name",
                           "start_seconds", "duration_seconds") if k in clip})
    if not items:
        raise SystemExit("error: give at least one input file or --input-json")
    return items


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="normalize_loudness.py",
        description="Measure LUFS with ffmpeg loudnorm and emit a JSON gain plan.")
    p.add_argument("inputs", nargs="*", help="media files to measure")
    p.add_argument("--input-json", help='JSON file: {"clips":[{"source":...,'
                                        '"clip_id":...,"start_seconds":...}]}')
    p.add_argument("--preset", choices=sorted(PRESETS),
                   help="target preset (explicit flags below override it)")
    p.add_argument("--target-lufs", type=float, help="integrated target, LUFS (-70..-5)")
    p.add_argument("--true-peak", type=float, help="true-peak ceiling, dBTP (-9..0)")
    p.add_argument("--lra", type=float, help="loudness range target, LU (1..50)")
    p.add_argument("--max-gain-db", type=float, default=24.0,
                   help="never plan more gain than this (default 24)")
    p.add_argument("--min-gain-db", type=float, default=-60.0,
                   help="never plan less gain than this (default -60)")
    p.add_argument("--dual-mono", action="store_true",
                   help="treat mono as dual-mono (+3 LU compensation, broadcast)")
    p.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "ffmpeg",
                   help="ffmpeg binary (default: from PATH)")
    p.add_argument("--timeout", type=float, default=600.0,
                   help="per-file ffmpeg timeout in seconds (default 600)")
    p.add_argument("--plan-out", help="write plan JSON here (default: stdout)")
    p.add_argument("--apply-dir",
                   help="also render normalized copies into this directory "
                        "(second linear loudnorm pass); plan is still emitted")
    p.add_argument("--pretty", action="store_true", help="indent the plan JSON")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    target, peak, lra = PRESETS.get(args.preset, (-14.0, -1.0, 11.0))
    if args.target_lufs is not None:
        target = args.target_lufs
    if args.true_peak is not None:
        peak = args.true_peak
    if args.lra is not None:
        lra = args.lra
    for name, value, (lo, hi) in (("--target-lufs", target, I_RANGE),
                                  ("--true-peak", peak, TP_RANGE),
                                  ("--lra", lra, LRA_RANGE)):
        if not lo <= value <= hi:
            print(f"error: {name}={value:g} outside loudnorm range {lo:g}..{hi:g}",
                  file=sys.stderr)
            return 2
    if not math.isfinite(args.timeout) or args.timeout <= 0:
        print("error: --timeout must be a finite number > 0", file=sys.stderr)
        return 2
    if not (math.isfinite(args.max_gain_db)
            and math.isfinite(args.min_gain_db)):
        print("error: --max-gain-db/--min-gain-db must be finite",
              file=sys.stderr)
        return 2
    if args.max_gain_db < args.min_gain_db:
        print("error: --max-gain-db must be >= --min-gain-db", file=sys.stderr)
        return 2

    items = load_items(args)
    apply_dir = Path(args.apply_dir) if args.apply_dir else None
    if apply_dir:
        apply_dir.mkdir(parents=True, exist_ok=True)

    operations, errors = [], []
    for item in items:
        try:
            measured = measure(
                args.ffmpeg, item["source"], target_lufs=target, true_peak=peak,
                lra=lra, dual_mono=args.dual_mono,
                start=_finite(item.get("start_seconds")),
                duration=_finite(item.get("duration_seconds")),
                timeout=args.timeout)
            op = plan_item(item, measured, target_lufs=target, true_peak=peak,
                           max_gain_db=args.max_gain_db, min_gain_db=args.min_gain_db)
            if apply_dir:
                op["rendered_output"] = render_normalized(
                    args.ffmpeg, item, measured, apply_dir, target_lufs=target,
                    true_peak=peak, lra=lra, dual_mono=args.dual_mono,
                    timeout=args.timeout)
            operations.append(op)
        except RuntimeError as exc:
            errors.append({"source": item["source"],
                           **({"clip_id": item["clip_id"]} if item.get("clip_id") else {}),
                           "error": str(exc)})

    plan = {
        "schema": "mcplive.script-plan/1",
        "script": "normalize-loudness",
        "version": 1,
        "dry_run": apply_dir is None,
        "parameters": {
            "preset": args.preset, "target_lufs": target, "true_peak_dbtp": peak,
            "lra_lu": lra, "max_gain_db": args.max_gain_db,
            "min_gain_db": args.min_gain_db, "dual_mono": args.dual_mono,
        },
        "operations": operations,
        "errors": errors,
        "summary": {"requested": len(items), "planned": len(operations),
                    "failed": len(errors)},
    }
    text = json.dumps(plan, indent=2 if args.pretty else None, ensure_ascii=False)
    if args.plan_out:
        Path(args.plan_out).write_text(text + "\n", encoding="utf-8")
        print(f"plan: {len(operations)}/{len(items)} planned -> {args.plan_out}",
              file=sys.stderr)
    else:
        print(text)
    for err in errors:
        print(f"warning: {err['source']}: {err['error']}", file=sys.stderr)
    if not operations:
        return 3
    return 4 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
