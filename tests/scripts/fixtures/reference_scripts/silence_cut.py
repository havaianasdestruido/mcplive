#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Reference/oracle implementation of the Phase 18 "cut silences" script.

This is a *test fixture*, not the shipped library script: it implements the
documented contract (manifest parameters in, JSON segments out, traceback
on stderr + non-zero exit on error) with stdlib + ffmpeg/ffprobe only, so
tests/scripts can exercise the contract end-to-end with synthetic media
before/without the real library. When the shipped script lands, point
MCPLIVE_SCRIPTS_DIR at it and the same expectations apply.

Parameters (see fixtures/manifests/valid/silence-cut.json):
  threshold_db   audio below this dBFS level counts as silence
  min_silence_s  shortest silent gap that gets cut
  pad_before_s / pad_after_s  breathing room kept around kept segments
  min_segment_s  kept segments shorter than this are dropped

Output JSON: {"duration": s, "segments": [{"start","end"}...] (kept),
              "removed": [{"start","end"}...] (silent ranges cut)}
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

DEFAULTS = {
    "threshold_db": -40.0,
    "min_silence_s": 0.5,
    "pad_before_s": 0.1,
    "pad_after_s": 0.1,
    "min_segment_s": 0.2,
}
RANGES = {
    "threshold_db": (-80.0, 0.0),
    "min_silence_s": (0.05, 10.0),
    "pad_before_s": (0.0, 2.0),
    "pad_after_s": (0.0, 2.0),
    "min_segment_s": (0.0, 5.0),
}


def validate_params(raw: dict) -> dict:
    params = dict(DEFAULTS)
    for key, value in raw.items():
        if key not in DEFAULTS:
            raise ValueError(f"unknown parameter {key!r}; "
                             f"valid: {sorted(DEFAULTS)}")
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise ValueError(f"parameter {key!r} must be a number, got {value!r}")
        lo, hi = RANGES[key]
        if not lo <= value <= hi:
            raise ValueError(f"parameter {key!r}={value} outside [{lo}, {hi}]")
        params[key] = float(value)
    return params


def probe_duration(path: Path) -> float:
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        raise RuntimeError("ffprobe not found on PATH")
    proc = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "format=duration",
         "-of", "json", str(path)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"ffprobe failed for {path}: {proc.stderr.strip()}")
    return float(json.loads(proc.stdout)["format"]["duration"])


def detect_silences(path: Path, threshold_db: float,
                    min_silence_s: float) -> list[tuple[float, float]]:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found on PATH")
    proc = subprocess.run(
        [ffmpeg, "-hide_banner", "-i", str(path), "-af",
         f"silencedetect=noise={threshold_db}dB:d={min_silence_s}",
         "-f", "null", "-"], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"ffmpeg silencedetect failed for {path}: "
                           f"{proc.stderr.strip()[-500:]}")
    silences: list[tuple[float, float]] = []
    start: float | None = None
    for line in proc.stderr.splitlines():
        match = re.search(r"silence_start:\s*([0-9.]+)", line)
        if match:
            start = float(match.group(1))
            continue
        match = re.search(r"silence_end:\s*([0-9.]+)", line)
        if match and start is not None:
            silences.append((start, float(match.group(1))))
            start = None
    if start is not None:
        # Silence running to EOF: ffmpeg reports no silence_end.
        silences.append((start, float("inf")))
    return silences


def kept_segments(duration: float, silences: list[tuple[float, float]],
                  params: dict) -> list[dict]:
    # Close a trailing silence that ffmpeg reports without silence_end.
    closed = [(s, min(e, duration)) for s, e in silences if s < duration]
    kept: list[list[float]] = []
    cursor = 0.0
    for start, end in closed:
        if start > cursor:
            kept.append([cursor, start])
        cursor = max(cursor, end)
    if cursor < duration:
        kept.append([cursor, duration])
    # Padding, clamped to the media and merged when pads overlap.
    padded: list[list[float]] = []
    for start, end in kept:
        start = max(0.0, start - params["pad_before_s"])
        end = min(duration, end + params["pad_after_s"])
        if padded and start <= padded[-1][1]:
            padded[-1][1] = max(padded[-1][1], end)
        else:
            padded.append([start, end])
    return [{"start": round(s, 3), "end": round(e, 3)}
            for s, e in padded if e - s >= params["min_segment_s"]]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--params", default="{}")
    args = parser.parse_args(argv)

    params = validate_params(json.loads(args.params))
    source = Path(args.input)
    if not source.is_file():
        raise FileNotFoundError(f"input media not found: {source}")
    duration = probe_duration(source)
    silences = detect_silences(source, params["threshold_db"],
                               params["min_silence_s"])
    result = {
        "duration": round(duration, 3),
        "segments": kept_segments(duration, silences, params),
        "removed": [{"start": round(s, 3), "end": round(min(e, duration), 3)}
                    for s, e in silences],
        "params": params,
    }
    Path(args.output).write_text(json.dumps(result, indent=2) + "\n",
                                 encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
