#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 MCPLive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Reframe a clip to a target aspect ratio, following a face.

Part of MCPLive Phase 18 (Python scripts inside the editor). This script is
deliberately standalone: the editor/MCP runner invokes it with parameters and
consumes the JSON it emits; it never edits a project by itself.

Output
------
JSON (schema ``mcplive.reframe-face/v1``) with keyframes for the Kdenlive
Transform effect (``qtblend``, parameter ``rect``). Each keyframe carries:

* ``rect``      -- ``"x y w h opacity"`` destination rectangle, ready to hand
                   to the MCP keyframe tool / the editor runner. The source
                   frame is scaled so the crop fills the project frame, so
                   ``x``/``y`` are usually negative (that is expected).
* ``crop_rect`` -- ``[x, y, w, h]`` crop window in *source* pixels, for
                   consumers that prefer a crop effect or ffmpeg ``crop=``.
* ``source``    -- ``face`` (detected), ``held`` (last known position held
                   through a short detection gap) or ``fallback-center``
                   (no face: centred crop). Never silently pretends a
                   fallback was a detection.

Detection backends (``--backend auto`` picks the best available)
-----------------------------------------------------------------
1. ``yunet``  -- OpenCV ``FaceDetectorYN``; needs ``--model`` pointing at a
                 YuNet ONNX file (OpenCV Zoo). Best quality.
2. ``haar``   -- OpenCV Haar cascade shipped with opencv-python. No model
                 download, frontal faces only, weaker in profile/low light.
3. ``detections`` -- precomputed detections from ``--detections-json``
                 (e.g. a Phase 15 model, MediaPipe, or a test fixture).
                 Needs no OpenCV at all.

Honest fallback
---------------
If no backend can run (no OpenCV, no model) or no face is ever found, the
script does not invent a track: with ``--fallback center`` (default) it emits
a single centred-crop keyframe, sets ``status: "fallback"``, records the
reason in ``warnings`` and prints it to stderr. With ``--fallback fail`` it
emits ``status: "error"`` with no keyframes and exits 3, so a caller that
must not publish an untracked reframe can stop.

Exit codes: 0 ok/fallback, 2 usage/input error, 3 fallback=fail triggered.
"""

from __future__ import annotations

import argparse
import json
import math
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

SCHEMA = "mcplive.reframe-face/v1"
VERSION = "1.0.0"


# --------------------------------------------------------------------------
# Small value types / helpers (pure, unit-tested without OpenCV)
# --------------------------------------------------------------------------

@dataclass
class Face:
    x: float
    y: float
    w: float
    h: float
    confidence: float = 1.0

    @property
    def cx(self) -> float:
        return self.x + self.w / 2.0

    @property
    def cy(self) -> float:
        return self.y + self.h / 2.0

    @property
    def area(self) -> float:
        return max(0.0, self.w) * max(0.0, self.h)

    def as_list(self) -> list[float]:
        return [round(v, 2) for v in (self.x, self.y, self.w, self.h)]


@dataclass
class Sample:
    frame: int          # frame number relative to clip start (+ start offset)
    time: float         # seconds relative to clip start
    face: Face | None
    source: str = "face"  # face | held | fallback-center


def parse_aspect(text: str) -> float:
    """'9:16', '9/16' or '0.5625' -> width/height float > 0."""
    text = text.strip()
    for sep in (":", "/"):
        if sep in text:
            a, _, b = text.partition(sep)
            try:
                w, h = float(a), float(b)
            except ValueError:
                raise ValueError(f"invalid aspect {text!r}; use e.g. 9:16") from None
            if w <= 0 or h <= 0:
                raise ValueError(f"aspect components must be > 0, got {text!r}")
            return w / h
    try:
        value = float(text)
    except ValueError:
        raise ValueError(f"invalid aspect {text!r}; use e.g. 9:16") from None
    if value <= 0:
        raise ValueError(f"aspect must be > 0, got {text!r}")
    return value


def crop_size(src_w: int, src_h: int, aspect: float, zoom: float = 1.0) -> tuple[float, float]:
    """Largest crop of `aspect` inside the source, tightened by `zoom` (>=1)."""
    if src_w <= 0 or src_h <= 0:
        raise ValueError("source dimensions must be positive")
    if zoom < 1.0:
        raise ValueError("zoom must be >= 1.0 (1.0 = widest crop for the aspect)")
    if src_w / src_h > aspect:      # source wider than target: height-limited
        crop_h = float(src_h)
        crop_w = crop_h * aspect
    else:                            # source taller/narrower: width-limited
        crop_w = float(src_w)
        crop_h = crop_w / aspect
    return crop_w / zoom, crop_h / zoom


def clamp(value: float, lo: float, hi: float) -> float:
    return lo if value < lo else hi if value > hi else value


def crop_origin(face: Face | None, src_w: int, src_h: int,
                crop_w: float, crop_h: float, margin: float,
                vertical_bias: float) -> tuple[float, float]:
    """Top-left of the crop window.

    With a face: centre it horizontally, place its centre at
    `vertical_bias` of the crop height (0.42 leaves headroom), then clamp so
    the window stays inside the source and, where the source allows it, the
    face keeps at least `margin` (fraction of the crop size) from the left /
    right / top edges. The bottom margin is not enforced: heads sit high in
    frame and shoulders may legitimately run to the bottom edge.
    Without a face: centred crop.
    """
    max_x = max(0.0, src_w - crop_w)
    max_y = max(0.0, src_h - crop_h)
    if face is None:
        return max_x / 2.0, max_y / 2.0
    x = face.cx - crop_w / 2.0
    y = face.cy - crop_h * vertical_bias
    # Margin-aware clamping: prefer keeping `margin` of crop between the face
    # box and the side/top edges; the source bounds always win.
    mx = margin * crop_w
    my = margin * crop_h
    x = clamp(x, face.x + face.w + mx - crop_w, face.x - mx) \
        if face.w + 2 * mx <= crop_w else x
    y = min(y, face.y - my) if face.h + my <= crop_h else y
    return clamp(x, 0.0, max_x), clamp(y, 0.0, max_y)


def project_size(aspect: float, width: int | None, height: int | None) -> tuple[int, int]:
    """Project (output) frame size; defaults to 1080 on the short side."""
    if width and height:
        return width, height
    if width:
        return width, _even(round(width / aspect))
    if height:
        return _even(round(height * aspect)), height
    if aspect < 1.0:
        return 1080, _even(round(1080 / aspect))
    return _even(round(1080 * aspect)), 1080


def _clean(v: float) -> float:
    """Round for JSON, normalising -0.0 to 0.0."""
    return round(v, 2) + 0.0


def _even(v: int) -> int:
    return max(2, v if v % 2 == 0 else v + 1)


def dest_rect(crop_x: float, crop_y: float, crop_w: float, crop_h: float,
              src_w: int, src_h: int, proj_w: int, proj_h: int) -> list[float]:
    """qtblend `rect` (x y w h) placing the source so the crop fills the frame.

    Scale is derived from the crop, so the crop window maps exactly onto the
    project frame; the rest of the source falls outside (negative x/y).
    """
    scale = proj_w / crop_w
    # proj aspect == crop aspect by construction; guard against rounding.
    if abs(proj_h / crop_h - scale) > 0.02 * scale:
        scale = max(proj_w / crop_w, proj_h / crop_h)
    return [-crop_x * scale, -crop_y * scale, src_w * scale, src_h * scale]


def smooth_samples(samples: list[Sample], smoothing: float,
                   max_pan_speed: float, deadzone: float) -> list[tuple[float, float]]:
    """Smooth face centres (EMA + optional pan-speed cap + deadzone).

    `smoothing` 0 = raw centres, 0.85 (default) = strong smoothing,
    approaching 1 = almost frozen. Returns one (cx, cy) per sample; samples
    without a face carry the previous centre (or None before the first face,
    represented by the caller as fallback).
    """
    alpha = 1.0 - smoothing
    out: list[tuple[float, float] | None] = []
    prev: tuple[float, float] | None = None
    prev_time = 0.0
    for s in samples:
        if s.face is None:
            out.append(prev)
            continue
        target = (s.face.cx, s.face.cy)
        if prev is None:
            cur = target
        else:
            # Time-aware EMA: alpha is per 1/30s step, scaled by real dt so
            # the feel does not change with --sample-fps.
            dt = max(0.0, s.time - prev_time)
            a = 1.0 - (1.0 - alpha) ** max(dt * 30.0, 0.0) if dt > 0 else alpha
            cur = (prev[0] + a * (target[0] - prev[0]),
                   prev[1] + a * (target[1] - prev[1]))
            if deadzone > 0 and math.hypot(cur[0] - prev[0], cur[1] - prev[1]) < deadzone:
                cur = prev
            if max_pan_speed > 0 and dt > 0:
                dx, dy = cur[0] - prev[0], cur[1] - prev[1]
                dist = math.hypot(dx, dy)
                limit = max_pan_speed * dt
                if dist > limit > 0:
                    cur = (prev[0] + dx * limit / dist, prev[1] + dy * limit / dist)
        out.append(cur)
        prev, prev_time = cur, s.time
    return out  # type: ignore[return-value]


def pick_face(faces: list[Face], min_confidence: float, face_index: int) -> Face | None:
    """Largest face by default; `face_index` >= 0 picks by descending size."""
    usable = [f for f in faces if f.confidence >= min_confidence and f.w > 0 and f.h > 0]
    if not usable:
        return None
    usable.sort(key=lambda f: f.area, reverse=True)
    if face_index >= 0:
        return usable[face_index] if face_index < len(usable) else None
    return usable[0]


def reduce_keyframes(points: list[dict], epsilon: float,
                     max_interval: float) -> list[dict]:
    """Drop keyframes whose crop centre barely moved since the last kept one.

    Always keeps the first, the last, any change of `source`, and one at
    least every `max_interval` seconds so long static shots still anchor.
    """
    if len(points) <= 2:
        return points
    kept = [points[0]]
    for p in points[1:-1]:
        last = kept[-1]
        moved = math.hypot(p["_cx"] - last["_cx"], p["_cy"] - last["_cy"])
        if (moved >= epsilon or p["source"] != last["source"]
                or p["time"] - last["time"] >= max_interval):
            kept.append(p)
    if kept[-1] is not points[-1]:
        kept.append(points[-1])
    return kept


# --------------------------------------------------------------------------
# Probing / detection backends
# --------------------------------------------------------------------------

@dataclass
class SourceInfo:
    path: str | None
    width: int
    height: int
    fps: float
    duration: float | None = None
    frames: int | None = None


def probe_with_ffprobe(path: str) -> SourceInfo:
    cmd = ["ffprobe", "-v", "error", "-select_streams", "v:0",
           "-show_entries", "stream=width,height,avg_frame_rate,r_frame_rate,nb_frames,duration",
           "-show_entries", "format=duration", "-of", "json", path]
    try:
        raw = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise RuntimeError(f"ffprobe failed to run: {exc}") from exc
    if raw.returncode != 0:
        raise RuntimeError(f"ffprobe could not read {path!r}: {raw.stderr.strip()[:300]}")
    data = json.loads(raw.stdout or "{}")
    streams = data.get("streams") or []
    if not streams:
        raise RuntimeError(f"no video stream in {path!r}")
    st = streams[0]
    fps = 0.0
    for key in ("avg_frame_rate", "r_frame_rate"):
        num, _, den = str(st.get(key, "0/1")).partition("/")
        try:
            if float(den or 1):
                fps = float(num) / float(den or 1)
        except ValueError:
            pass
        if fps > 0:
            break
    duration = st.get("duration") or (data.get("format") or {}).get("duration")
    return SourceInfo(path=path, width=int(st["width"]), height=int(st["height"]),
                      fps=fps or 30.0,
                      duration=float(duration) if duration else None,
                      frames=int(st["nb_frames"]) if str(st.get("nb_frames", "")).isdigit() else None)


def _import_cv2():
    try:
        import cv2  # noqa: PLC0415 - optional dependency, imported lazily
        return cv2
    except ImportError:
        return None


def detect_in_video(path: str, info: SourceInfo, args, warnings: list[str]) -> list[Sample] | None:
    """Sample frames and detect faces. Returns None if no backend can run."""
    cv2 = _import_cv2()
    if cv2 is None:
        warnings.append("OpenCV (cv2) is not installed, so no face detection could run; "
                        "install opencv-python or pass --detections-json.")
        return None

    detector = None
    backend = args.backend
    if backend in ("auto", "yunet") and args.model:
        if not Path(args.model).is_file():
            warnings.append(f"YuNet model not found: {args.model}")
            if backend == "yunet":
                return None
        elif hasattr(cv2, "FaceDetectorYN_create"):
            detector = ("yunet", cv2.FaceDetectorYN_create(
                args.model, "", (info.width, info.height),
                args.min_confidence, 0.3, 5000))
    if detector is None and backend in ("auto", "haar"):
        cascade_path = str(Path(cv2.data.haarcascades) / "haarcascade_frontalface_default.xml")
        cascade = cv2.CascadeClassifier(cascade_path)
        if cascade.empty():
            warnings.append(f"Haar cascade could not be loaded from {cascade_path}")
        else:
            detector = ("haar", cascade)
    if detector is None:
        warnings.append("no usable detection backend (need --model for YuNet or a Haar cascade)")
        return None
    args._backend_used = detector[0]

    cap = cv2.VideoCapture(path)
    if not cap.isOpened():
        warnings.append(f"OpenCV could not open {path!r} for decoding")
        return None
    fps = info.fps or cap.get(cv2.CAP_PROP_FPS) or 30.0
    start = max(0.0, args.in_point)
    end = start + args.duration if args.duration else (info.duration or float("inf"))
    step = max(1, round(fps / args.sample_fps)) if args.sample_fps > 0 else 1
    samples: list[Sample] = []
    frame_no = int(round(start * fps))
    cap.set(cv2.CAP_PROP_POS_FRAMES, frame_no)
    while True:
        ok, frame = cap.read()
        if not ok:
            break
        t = frame_no / fps
        if t > end:
            break
        if (frame_no - int(round(start * fps))) % step == 0:
            faces: list[Face] = []
            if detector[0] == "yunet":
                det = detector[1]
                det.setInputSize((frame.shape[1], frame.shape[0]))
                _, found = det.detect(frame)
                if found is not None:
                    for row in found:
                        faces.append(Face(float(row[0]), float(row[1]),
                                          float(row[2]), float(row[3]),
                                          float(row[-1])))
            else:
                gray = cv2.cvtColor(frame, cv2.COLOR_BGR2GRAY)
                for (x, y, w, h) in detector[1].detectMultiScale(
                        gray, scaleFactor=1.1, minNeighbors=5,
                        minSize=(max(20, info.width // 20), max(20, info.height // 20))):
                    faces.append(Face(float(x), float(y), float(w), float(h), 1.0))
            samples.append(Sample(frame=args.start_frame + frame_no - int(round(start * fps)),
                                  time=round(t - start, 6),
                                  face=pick_face(faces, args.min_confidence, args.face_index)))
        frame_no += 1
    cap.release()
    if not samples:
        warnings.append("no frames could be decoded from the video")
        return None
    return samples


def load_detections(path: str, args) -> tuple[SourceInfo, list[Sample]]:
    """Load precomputed detections.

    Accepted shapes (coordinates in source pixels unless "normalized": true):
      {"width":W,"height":H,"fps":F,"frames":[{"frame":0,"time":0.0,
        "faces":[{"x":..,"y":..,"w":..,"h":..,"confidence":..}]}]}
      {"frames":[{"frame":0,"faces":[[x,y,w,h], ...]}]}
      [ {"frame":0,"faces":[...]}, ... ]   (width/height via CLI then)
    """
    data = json.loads(Path(path).read_text(encoding="utf-8"))
    frames = data.get("frames") if isinstance(data, dict) else data
    if not isinstance(frames, list) or not frames:
        raise ValueError("detections JSON has no non-empty 'frames' list")
    width = int(data.get("width") or args.source_width or 0) if isinstance(data, dict) else int(args.source_width or 0)
    height = int(data.get("height") or args.source_height or 0) if isinstance(data, dict) else int(args.source_height or 0)
    if width <= 0 or height <= 0:
        raise ValueError("detections JSON needs width/height (or --source-width/--source-height)")
    fps = float(data.get("fps") or args.fps or 30.0) if isinstance(data, dict) else float(args.fps or 30.0)
    normalized = bool(data.get("normalized")) if isinstance(data, dict) else False
    samples: list[Sample] = []
    for entry in frames:
        frame_no = int(entry.get("frame", len(samples)))
        t = float(entry.get("time", frame_no / fps if fps else 0.0))
        faces: list[Face] = []
        for f in entry.get("faces") or []:
            if isinstance(f, (list, tuple)):
                x, y, w, h = (float(v) for v in f[:4])
                conf = float(f[4]) if len(f) > 4 else 1.0
            else:
                x, y = float(f["x"]), float(f["y"])
                w, h = float(f.get("w", f.get("width"))), float(f.get("h", f.get("height")))
                conf = float(f.get("confidence", f.get("score", 1.0)))
            if normalized:
                x, w = x * width, w * width
                y, h = y * height, h * height
            faces.append(Face(x, y, w, h, conf))
        samples.append(Sample(frame=args.start_frame + frame_no, time=t,
                              face=pick_face(faces, args.min_confidence, args.face_index)))
    samples.sort(key=lambda s: s.time)
    duration = samples[-1].time if samples else None
    return SourceInfo(path=None, width=width, height=height, fps=fps, duration=duration), samples


# --------------------------------------------------------------------------
# Pipeline
# --------------------------------------------------------------------------

def apply_hold(samples: list[Sample], hold_seconds: float) -> None:
    """Mark short detection gaps as 'held' (reuse last face box); longer gaps
    become 'fallback-center'. Samples before the first face are fallback."""
    last_face: Face | None = None
    last_time = 0.0
    for s in samples:
        if s.face is not None:
            s.source = "face"
            last_face, last_time = s.face, s.time
        elif last_face is not None and (s.time - last_time) <= hold_seconds:
            s.face, s.source = last_face, "held"
        else:
            s.source = "fallback-center"


def build_result(info: SourceInfo, samples: list[Sample] | None, args,
                 warnings: list[str], backend_used: str) -> dict:
    aspect = parse_aspect(args.aspect)
    proj_w, proj_h = project_size(aspect, args.project_width, args.project_height)
    crop_w, crop_h = crop_size(info.width, info.height, aspect, args.zoom)
    params = {
        "aspect": args.aspect, "smoothing": args.smoothing, "margin": args.margin,
        "zoom": args.zoom, "vertical_bias": args.vertical_bias,
        "sample_fps": args.sample_fps, "min_confidence": args.min_confidence,
        "face_index": args.face_index, "hold_seconds": args.hold_seconds,
        "max_pan_speed": args.max_pan_speed, "deadzone": args.deadzone,
        "keyframe_epsilon": args.keyframe_epsilon,
        "keyframe_max_interval": args.keyframe_max_interval,
        "fallback": args.fallback, "backend": backend_used,
        "start_frame": args.start_frame,
    }
    result: dict = {
        "schema": SCHEMA, "version": VERSION, "status": "ok",
        "source": {"path": info.path, "width": info.width, "height": info.height,
                   "fps": info.fps, "duration": info.duration, "frames": info.frames},
        "target": {"aspect": aspect, "width": proj_w, "height": proj_h},
        "params": params,
        "effect": {"id": "qtblend", "parameter": "rect", "interpolation": "linear",
                   "note": "rect is the destination rectangle in project pixels; "
                           "negative x/y are expected when the crop is off-centre."},
        "coverage": {"sampled": 0, "detected": 0, "held": 0, "fallback": 0, "ratio": 0.0},
        "warnings": warnings,
        "keyframes": [],
    }

    detected = 0
    points: list[dict] = []
    if samples:
        apply_hold(samples, args.hold_seconds)
        detected = sum(1 for s in samples if s.source == "face")
        centres = smooth_samples(samples, args.smoothing, args.max_pan_speed, args.deadzone)
        for s, centre in zip(samples, centres):
            if s.source == "fallback-center" or centre is None:
                ox, oy = crop_origin(None, info.width, info.height, crop_w, crop_h,
                                     args.margin, args.vertical_bias)
                face_list, conf = None, None
            else:
                # Rebuild a face box around the smoothed centre so margin
                # clamping uses the smoothed position, not the raw jitter.
                box = Face(centre[0] - s.face.w / 2.0, centre[1] - s.face.h / 2.0,
                           s.face.w, s.face.h, s.face.confidence)
                ox, oy = crop_origin(box, info.width, info.height, crop_w, crop_h,
                                     args.margin, args.vertical_bias)
                face_list, conf = s.face.as_list(), round(s.face.confidence, 4)
            rect = dest_rect(ox, oy, crop_w, crop_h, info.width, info.height, proj_w, proj_h)
            points.append({
                "frame": s.frame, "time": round(s.time, 6),
                "rect": " ".join(f"{_clean(v):.2f}" for v in rect) + " 1",
                "rect_xywh": [_clean(v) for v in rect],
                "crop_rect": [_clean(v) for v in (ox, oy, crop_w, crop_h)],
                "face": face_list, "confidence": conf, "source": s.source,
                "_cx": ox + crop_w / 2.0, "_cy": oy + crop_h / 2.0,
            })
        result["coverage"] = {
            "sampled": len(samples), "detected": detected,
            "held": sum(1 for s in samples if s.source == "held"),
            "fallback": sum(1 for s in samples if s.source == "fallback-center"),
            "ratio": round(detected / len(samples), 4) if samples else 0.0,
        }

    if detected == 0:
        reason = ("no face was detected in any sampled frame"
                  if samples else "face detection could not run")
        if args.fallback == "fail":
            result["status"] = "error"
            result["error"] = (f"{reason}; --fallback fail refuses to emit an "
                               "untracked reframe. See warnings.")
            warnings.append(result["error"])
            return result
        warnings.append(f"{reason}; emitting a centred crop instead of a face track "
                        "(status=fallback, source=fallback-center).")
        result["status"] = "fallback"
        ox, oy = crop_origin(None, info.width, info.height, crop_w, crop_h,
                             args.margin, args.vertical_bias)
        rect = dest_rect(ox, oy, crop_w, crop_h, info.width, info.height, proj_w, proj_h)
        points = [{
            "frame": args.start_frame, "time": 0.0,
            "rect": " ".join(f"{_clean(v):.2f}" for v in rect) + " 1",
            "rect_xywh": [_clean(v) for v in rect],
            "crop_rect": [_clean(v) for v in (ox, oy, crop_w, crop_h)],
            "face": None, "confidence": None, "source": "fallback-center",
            "_cx": ox + crop_w / 2.0, "_cy": oy + crop_h / 2.0,
        }]
    elif result["coverage"]["ratio"] < 0.5:
        warnings.append(f"face found in only {result['coverage']['ratio']:.0%} of sampled "
                        "frames; gaps are held then centred (see per-keyframe source).")

    kept = reduce_keyframes(points, args.keyframe_epsilon, args.keyframe_max_interval)
    for p in kept:
        p.pop("_cx", None)
        p.pop("_cy", None)
    result["keyframes"] = kept
    return result


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="reframe-face",
        description="Reframe a clip to a target aspect following a face; "
                    "emits qtblend rect keyframes as JSON.")
    p.add_argument("video", nargs="?", help="input video file (omit with --detections-json)")
    p.add_argument("--detections-json", help="precomputed detections JSON instead of detecting")
    p.add_argument("--output", "-o", help="write JSON here (default: stdout)")
    p.add_argument("--aspect", default="9:16", help="target aspect, e.g. 9:16, 1:1, 4:5 (default 9:16)")
    p.add_argument("--project-width", type=int, help="project frame width px (default: 1080 short side)")
    p.add_argument("--project-height", type=int, help="project frame height px")
    p.add_argument("--smoothing", type=float, default=0.85,
                   help="0=raw face centre, 0.85 default, <1; higher = slower, steadier pan")
    p.add_argument("--margin", type=float, default=0.08,
                   help="min. gap between face box and crop side/top edges, as a "
                        "fraction of crop size (default 0.08)")
    p.add_argument("--zoom", type=float, default=1.0,
                   help=">=1; 1 = widest crop for the aspect, 1.5 = 50%% tighter")
    p.add_argument("--vertical-bias", type=float, default=0.42,
                   help="face centre height inside the crop, 0=top 1=bottom (default 0.42)")
    p.add_argument("--backend", choices=("auto", "yunet", "haar", "detections"), default="auto")
    p.add_argument("--model", help="YuNet ONNX model path (enables the yunet backend)")
    p.add_argument("--sample-fps", type=float, default=5.0, help="detection samples per second (default 5)")
    p.add_argument("--min-confidence", type=float, default=0.6, help="minimum detection confidence (default 0.6)")
    p.add_argument("--face-index", type=int, default=-1,
                   help="-1 = largest face (default); 0,1,... = nth largest")
    p.add_argument("--hold-seconds", type=float, default=1.0,
                   help="hold last face position through gaps up to this long (default 1.0)")
    p.add_argument("--max-pan-speed", type=float, default=0.0,
                   help="cap crop-centre speed in source px/s; 0 = unlimited (default)")
    p.add_argument("--deadzone", type=float, default=2.0,
                   help="ignore centre moves smaller than this many source px (default 2)")
    p.add_argument("--keyframe-epsilon", type=float, default=4.0,
                   help="drop keyframes moving the crop centre less than this (source px, default 4)")
    p.add_argument("--keyframe-max-interval", type=float, default=2.0,
                   help="emit a keyframe at least this often, seconds (default 2)")
    p.add_argument("--fallback", choices=("center", "fail"), default="center",
                   help="center = centred crop + status fallback; fail = error, exit 3")
    p.add_argument("--in-point", type=float, default=0.0, help="start analysing at this second")
    p.add_argument("--duration", type=float, default=0.0, help="analyse only this many seconds (0 = all)")
    p.add_argument("--start-frame", type=int, default=0,
                   help="frame number of the clip start on the timeline (added to keyframes)")
    p.add_argument("--source-width", type=int, help="source width when detections JSON lacks it")
    p.add_argument("--source-height", type=int, help="source height when detections JSON lacks it")
    p.add_argument("--fps", type=float, help="fps when detections JSON lacks it")
    return p


def validate(args) -> str | None:
    if not args.video and not args.detections_json:
        return "pass a video file or --detections-json"
    if args.video and not Path(args.video).is_file():
        return f"video not found: {args.video}"
    if args.detections_json and not Path(args.detections_json).is_file():
        return f"detections JSON not found: {args.detections_json}"
    if not 0.0 <= args.smoothing < 1.0:
        return "--smoothing must be in [0, 1)"
    if not 0.0 <= args.margin < 0.5:
        return "--margin must be in [0, 0.5)"
    if not math.isfinite(args.zoom) or args.zoom < 1.0:
        return "--zoom must be a finite number >= 1.0"
    if not 0.0 < args.vertical_bias < 1.0:
        return "--vertical-bias must be in (0, 1)"
    if not math.isfinite(args.sample_fps) or args.sample_fps <= 0:
        return "--sample-fps must be a finite number > 0"
    for name in ("project_width", "project_height",
                 "source_width", "source_height"):
        value = getattr(args, name)
        if value is not None and value <= 0:
            return f"--{name.replace('_', '-')} must be > 0"
    if args.fps is not None and (not math.isfinite(args.fps) or args.fps <= 0):
        return "--fps must be a finite number > 0"
    for name in ("hold_seconds", "max_pan_speed", "deadzone",
                 "keyframe_epsilon", "keyframe_max_interval",
                 "in_point", "duration"):
        value = getattr(args, name)
        if not math.isfinite(value) or value < 0:
            return f"--{name.replace('_', '-')} must be a finite number >= 0"
    if args.face_index < -1:
        return "--face-index must be >= -1"
    if not 0.0 <= args.min_confidence <= 1.0:
        return "--min-confidence must be in [0, 1]"
    try:
        parse_aspect(args.aspect)
    except ValueError as exc:
        return str(exc)
    return None


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    args._backend_used = "none"
    error = validate(args)
    if error:
        print(f"reframe-face: {error}", file=sys.stderr)
        return 2
    warnings: list[str] = []
    try:
        if args.detections_json:
            info, samples = load_detections(args.detections_json, args)
            if args.video:  # keep the real path/fps metadata when both given
                try:
                    probed = probe_with_ffprobe(args.video)
                    info.path, info.fps = probed.path, probed.fps
                    info.duration, info.frames = probed.duration, probed.frames
                except RuntimeError as exc:
                    warnings.append(str(exc))
            backend_used = "detections"
        else:
            info = probe_with_ffprobe(args.video)
            samples = detect_in_video(args.video, info, args, warnings)
            backend_used = args._backend_used
        result = build_result(info, samples, args, warnings, backend_used)
    except (RuntimeError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"reframe-face: {exc}", file=sys.stderr)
        return 2
    for warning in result["warnings"]:
        print(f"reframe-face: warning: {warning}", file=sys.stderr)
    try:
        # allow_nan=False: NaN/Infinity are not valid JSON for strict
        # parsers (Qt/C++ runner); fail clean instead of emitting them.
        text = json.dumps(result, indent=2, ensure_ascii=False,
                          allow_nan=False) + "\n"
        if args.output:
            Path(args.output).write_text(text, encoding="utf-8")
        else:
            sys.stdout.write(text)
    except (OSError, ValueError) as exc:
        print(f"reframe-face: cannot write output: {exc}", file=sys.stderr)
        return 2
    return 3 if result["status"] == "error" else 0


if __name__ == "__main__":
    raise SystemExit(main())
