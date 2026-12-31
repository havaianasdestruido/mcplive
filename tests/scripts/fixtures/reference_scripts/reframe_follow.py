#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Reference/oracle implementation of the Phase 18 "reframe following
subject" script (test fixture, not the shipped library script).

The shipped script gets subject positions from an AI model (Fase 15); this
oracle takes them as input JSON so the crop maths can be tested exactly:

  --input  {"width": W, "height": H,
            "frames": [{"t": seconds, "x": cx, "y": cy}, ...]}
           (x/y = subject centre in pixels)
  --params {"target_aspect": "9:16"|"1:1"|"4:5"|"16:9",
            "subject": "face"|"hand", "smoothing": 0..0.99, "zoom": 1..4}
  output   {"crops": [{"t", "x", "y", "w", "h"}, ...]}  (top-left + size,
           always inside the frame, aspect honoured to within 1 px)
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ASPECTS = {"9:16": 9 / 16, "1:1": 1.0, "4:5": 4 / 5, "16:9": 16 / 9}
DEFAULTS = {"target_aspect": "9:16", "subject": "face",
            "smoothing": 0.8, "zoom": 1.0}


def validate_params(raw: dict) -> dict:
    params = dict(DEFAULTS)
    for key, value in raw.items():
        if key not in DEFAULTS:
            raise ValueError(f"unknown parameter {key!r}; "
                             f"valid: {sorted(DEFAULTS)}")
        params[key] = value
    if params["target_aspect"] not in ASPECTS:
        raise ValueError(f"target_aspect must be one of {sorted(ASPECTS)}, "
                         f"got {params['target_aspect']!r}")
    if params["subject"] not in ("face", "hand"):
        raise ValueError(f"subject must be 'face' or 'hand', "
                         f"got {params['subject']!r}")
    for key, lo, hi in (("smoothing", 0.0, 0.99), ("zoom", 1.0, 4.0)):
        value = params[key]
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            raise ValueError(f"parameter {key!r} must be a number, got {value!r}")
        if not lo <= value <= hi:
            raise ValueError(f"parameter {key!r}={value} outside [{lo}, {hi}]")
        params[key] = float(value)
    return params


def crop_size(width: int, height: int, aspect: float,
              zoom: float) -> tuple[int, int]:
    if width / height > aspect:      # frame wider than target: height-bound
        h = height
        w = round(h * aspect)
    else:                            # width-bound
        w = width
        h = round(w / aspect)
    w = max(2, round(w / zoom))
    h = max(2, round(w / aspect))
    if h > height:                   # rounding guard
        h = height
        w = round(h * aspect)
    return min(w, width), min(h, height)


def compute_crops(data: dict, params: dict) -> list[dict]:
    width, height = int(data["width"]), int(data["height"])
    if width <= 0 or height <= 0:
        raise ValueError(f"invalid frame size {width}x{height}")
    frames = data.get("frames")
    if not isinstance(frames, list) or not frames:
        raise ValueError("input must contain a non-empty 'frames' list")
    aspect = ASPECTS[params["target_aspect"]]
    w, h = crop_size(width, height, aspect, params["zoom"])
    smoothing = params["smoothing"]
    crops = []
    cx = cy = None
    for frame in frames:
        tx, ty = float(frame["x"]), float(frame["y"])
        if cx is None:
            cx, cy = tx, ty
        else:  # exponential smoothing: centre lags behind the subject
            cx = smoothing * cx + (1 - smoothing) * tx
            cy = smoothing * cy + (1 - smoothing) * ty
        x = min(max(round(cx - w / 2), 0), width - w)
        y = min(max(round(cy - h / 2), 0), height - h)
        crops.append({"t": frame.get("t", 0), "x": x, "y": y, "w": w, "h": h})
    return crops


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--params", default="{}")
    args = parser.parse_args(argv)

    params = validate_params(json.loads(args.params))
    source = Path(args.input)
    if not source.is_file():
        raise FileNotFoundError(f"input not found: {source}")
    data = json.loads(source.read_text(encoding="utf-8"))
    result = {"crops": compute_crops(data, params), "params": params}
    Path(args.output).write_text(json.dumps(result, indent=2) + "\n",
                                 encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
