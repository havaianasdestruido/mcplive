#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Track a hand or an object through a video and emit keyframes as JSON.

Part of the mcplive Phase 18 in-editor Python script library. The same
parameters are declared in ``manifest.json`` next to this file, so the
editor UI and the MCP layer can present/collect them identically; this
script itself is a plain CLI with no editor dependency.

Backends (``--backend auto`` picks the best one available):

* ``mediapipe`` -- hand landmarks (mode ``hand`` only, no seed box needed).
  Requires the optional ``mediapipe`` + ``numpy`` packages.
* ``opencv`` -- OpenCV single-object tracker (CSRT/KCF/MOSSE) seeded with
  ``--bbox``. Requires the optional ``opencv-python`` package. Works for
  objects and for a hand treated as an object.
* ``template`` -- normalized-cross-correlation template matching seeded
  with ``--bbox``. Requires only ``numpy`` plus ``ffmpeg``/``ffprobe`` on
  PATH (both already needed by the editor). Fixed box size; best for
  rigid, textured targets that do not rotate/scale much.

Output JSON (schema ``mcplive.track-object/1``) contains normalized and
pixel keyframes, visibility segments, run statistics and a ready-to-paste
Kdenlive/MLT animated-rect string (``frame=x y w h opacity;...``) so a
caller can attach e.g. a Transform effect or a title that follows the
target. See README.md for the full schema and parameter reference.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

SCHEMA = "mcplive.track-object/1"
SCRIPT_ID = "track-object"
SCRIPT_VERSION = "1.0.0"


class TrackError(RuntimeError):
    """User-facing failure (bad input, missing dependency, no seed...)."""


# --------------------------------------------------------------------------
# Data model
# --------------------------------------------------------------------------

@dataclass
class Detection:
    frame: int
    time: float
    # Pixel bbox in source coordinates, or None when the target is lost.
    bbox: tuple[float, float, float, float] | None
    confidence: float
    interpolated: bool = False

    @property
    def visible(self) -> bool:
        return self.bbox is not None


@dataclass
class VideoInfo:
    path: str
    width: int
    height: int
    fps: float
    duration: float
    frame_count: int | None


@dataclass
class Params:
    input: str
    output: str | None = None
    mode: str = "object"               # object | hand
    backend: str = "auto"              # auto | mediapipe | opencv | template
    bbox: tuple[float, float, float, float] | None = None
    bbox_normalized: bool = False
    start: float = 0.0                 # seconds
    end: float | None = None           # seconds
    step: int = 1                      # analyse every Nth frame
    analysis_width: int = 640          # downscale width for analysis (0 = native)
    search_radius: int = 96            # template backend, analysis pixels
    min_confidence: float = 0.45
    max_gap: int = 12                  # frames; gaps <= this are interpolated
    smoothing: int = 5                 # moving-average window, samples (odd)
    epsilon: float = 2.0               # keyframe reduction threshold, source px
    max_keyframe_interval: int = 0     # force a keyframe every N frames (0=off)
    anchor: str = "center"             # center|top-left|top|... (see ANCHORS)
    hand_landmark: str = "palm"        # palm|wrist|index_tip|thumb_tip
    hand_index: int = 0                # which detected hand (0 = first)
    bbox_padding: float = 0.15         # mediapipe: grow landmark bbox by ratio
    tracker: str = "csrt"              # opencv: csrt|kcf|mosse
    template_update: float = 0.0       # template adaptation rate 0..0.5
    extra: dict = field(default_factory=dict)


ANCHORS = {
    "center": (0.5, 0.5),
    "top-left": (0.0, 0.0),
    "top": (0.5, 0.0),
    "top-right": (1.0, 0.0),
    "left": (0.0, 0.5),
    "right": (1.0, 0.5),
    "bottom-left": (0.0, 1.0),
    "bottom": (0.5, 1.0),
    "bottom-right": (1.0, 1.0),
}

HAND_LANDMARKS = {"wrist": 0, "thumb_tip": 4, "index_tip": 8}
PALM_LANDMARKS = (0, 5, 9, 13, 17)


# --------------------------------------------------------------------------
# Probing / frame sources
# --------------------------------------------------------------------------

def probe(path: str) -> VideoInfo:
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        raise TrackError("ffprobe not found on PATH (needed to read the video)")
    if not Path(path).is_file():
        raise TrackError(f"input file not found: {path}")
    cmd = [ffprobe, "-v", "error", "-select_streams", "v:0",
           "-show_entries", "stream=width,height,r_frame_rate,avg_frame_rate,"
                           "duration,nb_frames:format=duration",
           "-of", "json", path]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired as exc:
        raise TrackError(f"ffprobe timed out probing {path}") from exc
    if proc.returncode != 0:
        raise TrackError(f"ffprobe failed for {path}: {proc.stderr.strip()}")
    data = json.loads(proc.stdout)
    streams = data.get("streams") or []
    if not streams:
        raise TrackError(f"no video stream in {path}")
    s = streams[0]

    def rate(value: str | None) -> float:
        if not value or "/" not in value:
            return 0.0
        num, den = value.split("/", 1)
        return float(num) / float(den) if float(den) else 0.0

    fps = rate(s.get("avg_frame_rate")) or rate(s.get("r_frame_rate"))
    if fps <= 0:
        raise TrackError(f"could not determine frame rate of {path}")
    duration = float(s.get("duration") or data.get("format", {}).get("duration") or 0)
    nb = s.get("nb_frames")
    return VideoInfo(path=path, width=int(s["width"]), height=int(s["height"]),
                     fps=fps, duration=duration,
                     frame_count=int(nb) if nb and str(nb).isdigit() else None)


def analysis_size(info: VideoInfo, analysis_width: int) -> tuple[int, int, float]:
    """Return (width, height, scale) of the frames used for analysis."""
    if analysis_width <= 0 or analysis_width >= info.width:
        return info.width, info.height, 1.0
    scale = analysis_width / info.width
    height = max(2, round(info.height * scale / 2) * 2)
    return analysis_width, height, scale


def ffmpeg_frames(info: VideoInfo, params: Params, width: int, height: int,
                  pix_fmt: str):
    """Yield (frame_index, time, raw_bytes) for every ``step``-th frame."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise TrackError("ffmpeg not found on PATH (needed to decode frames)")
    channels = 1 if pix_fmt == "gray" else 3
    vf = f"scale={width}:{height}"
    if params.step > 1:
        vf = f"select='not(mod(n\\,{params.step}))'," + vf
    cmd = [ffmpeg, "-v", "error"]
    if params.start > 0:
        cmd += ["-ss", f"{params.start:.6f}"]
    cmd += ["-i", info.path]
    if params.end is not None:
        cmd += ["-t", f"{max(0.0, params.end - params.start):.6f}"]
    # -vsync was renamed -fps_mode in ffmpeg 5.1 and removed in ffmpeg 9.
    version = subprocess.run([ffmpeg, "-version"], capture_output=True,
                             text=True, timeout=10).stdout
    match = re.search(r"ffmpeg version (\d+)\.(\d+)", version)
    modern = bool(match) and (int(match.group(1)), int(match.group(2))) >= (5, 1)
    cmd += ["-vf", vf, "-fps_mode" if modern else "-vsync", "vfr",
            "-f", "rawvideo", "-pix_fmt", pix_fmt, "-"]
    # stderr goes to a temp file, never a PIPE: nobody drains it while
    # frames stream, so a chatty/corrupt input fills the 64 KiB pipe
    # buffer and ffmpeg blocks forever writing errors (deadlock).
    import tempfile
    err_file = tempfile.TemporaryFile()
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=err_file)
    frame_bytes = width * height * channels
    start_frame = round(params.start * info.fps)
    index = 0
    try:
        while True:
            raw = proc.stdout.read(frame_bytes)
            if len(raw) < frame_bytes:
                break
            frame = start_frame + index * params.step
            yield frame, frame / info.fps, raw
            index += 1
    finally:
        if proc.stdout:
            proc.stdout.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        else:
            proc.wait()
    if index == 0:
        err_file.seek(0)
        err = err_file.read(4096).decode(errors="replace").strip()
        err_file.close()
        raise TrackError(f"ffmpeg decoded no frames from {info.path}"
                         + (f": {err}" if err else ""))


# --------------------------------------------------------------------------
# Template backend (numpy NCC)
# --------------------------------------------------------------------------

def ncc_map(image, template):
    """Normalized cross-correlation of ``template`` at every position.

    ``image``/``template`` are 2-D float arrays. Returns an array of shape
    (H-th+1, W-tw+1) with scores in [-1, 1]; entry [y, x] scores the
    template placed with its top-left corner at (x, y).
    """
    import numpy as np

    img = np.asarray(image, dtype=np.float64)
    tpl = np.asarray(template, dtype=np.float64)
    th, tw = tpl.shape
    h, w = img.shape
    if th > h or tw > w:
        raise TrackError("seed bbox is larger than the search window/frame")
    tpl_zero = tpl - tpl.mean()
    tpl_norm = math.sqrt(float((tpl_zero ** 2).sum()))
    if tpl_norm < 1e-9:
        raise TrackError("seed bbox has no texture (flat colour); "
                         "pick a box with visible detail")

    # Cross-correlation via FFT convolution with the flipped template.
    shape = (h + th, w + tw)
    conv = np.fft.irfft2(
        np.fft.rfft2(img, shape) * np.fft.rfft2(tpl_zero[::-1, ::-1], shape),
        shape)
    corr = conv[th - 1:h, tw - 1:w]

    # Local sums / squared sums via integral images.
    def window_sums(a):
        integral = np.zeros((h + 1, w + 1))
        integral[1:, 1:] = np.cumsum(np.cumsum(a, axis=0), axis=1)
        return (integral[th:, tw:] - integral[:-th, tw:]
                - integral[th:, :-tw] + integral[:-th, :-tw])

    n = th * tw
    sums = window_sums(img)
    sums_sq = window_sums(img * img)
    variance = np.maximum(sums_sq - sums * sums / n, 0.0)
    denom = np.sqrt(variance) * tpl_norm
    out = np.zeros_like(corr)
    np.divide(corr, denom, out=out, where=denom > 1e-9)
    return np.clip(out, -1.0, 1.0)


def seed_bbox_px(params: Params, info: VideoInfo) -> tuple[float, float, float, float]:
    if params.bbox is None:
        raise TrackError(
            f"mode '{params.mode}' with this backend needs a seed box: "
            "--bbox x,y,w,h (pixels, or 0..1 with --bbox-normalized)")
    x, y, w, h = params.bbox
    normalized = params.bbox_normalized or max(abs(v) for v in params.bbox) <= 1.0
    if normalized:
        x, w = x * info.width, w * info.width
        y, h = y * info.height, h * info.height
    if w < 4 or h < 4:
        raise TrackError(f"seed bbox too small: {w:.1f}x{h:.1f} px (min 4x4)")
    x = min(max(x, 0.0), info.width - w)
    y = min(max(y, 0.0), info.height - h)
    return x, y, w, h


def track_template(info: VideoInfo, params: Params) -> list[Detection]:
    import numpy as np

    aw, ah, scale = analysis_size(info, params.analysis_width)
    sx, sy, sw, sh = seed_bbox_px(params, info)
    # Seed in analysis coordinates.
    tx, ty = round(sx * scale), round(sy * scale)
    tw, th = max(4, round(sw * scale)), max(4, round(sh * scale))
    template = None
    last = (tx, ty)  # last top-left, analysis px
    detections: list[Detection] = []

    for frame, time, raw in ffmpeg_frames(info, params, aw, ah, "gray"):
        img = np.frombuffer(raw, dtype=np.uint8).reshape(ah, aw).astype(np.float64)
        if template is None:
            template = img[ty:ty + th, tx:tx + tw].copy()
            detections.append(Detection(frame, time, (sx, sy, sw, sh), 1.0))
            continue
        r = params.search_radius
        x0 = max(0, last[0] - r)
        y0 = max(0, last[1] - r)
        x1 = min(aw, last[0] + tw + r)
        y1 = min(ah, last[1] + th + r)
        scores = ncc_map(img[y0:y1, x0:x1], template)
        peak = int(np.argmax(scores))
        py, px = divmod(peak, scores.shape[1])
        confidence = float(scores[py, px])
        if confidence < params.min_confidence:
            detections.append(Detection(frame, time, None, confidence))
            continue  # keep searching around the last known position
        last = (x0 + px, y0 + py)
        if params.template_update > 0:
            patch = img[last[1]:last[1] + th, last[0]:last[0] + tw]
            a = min(params.template_update, 0.5)
            template = (1 - a) * template + a * patch
        bbox = (last[0] / scale, last[1] / scale, tw / scale, th / scale)
        detections.append(Detection(frame, time, bbox, confidence))
    return detections


# --------------------------------------------------------------------------
# OpenCV backend
# --------------------------------------------------------------------------

def track_opencv(info: VideoInfo, params: Params) -> list[Detection]:
    try:
        import cv2
    except ImportError as exc:
        raise TrackError("backend 'opencv' needs opencv-python "
                         "(pip install opencv-python) or use --backend template") from exc
    factories = {
        "csrt": ("TrackerCSRT_create",),
        "kcf": ("TrackerKCF_create",),
        "mosse": ("TrackerMOSSE_create",),
    }[params.tracker]
    tracker = None
    for name in factories:
        factory = getattr(cv2, name, None) or getattr(
            getattr(cv2, "legacy", None), name, None)
        if factory is not None:
            tracker = factory()
            break
    if tracker is None:
        raise TrackError(f"this OpenCV build has no {params.tracker.upper()} tracker")

    sx, sy, sw, sh = seed_bbox_px(params, info)
    aw, ah, scale = analysis_size(info, params.analysis_width)
    cap = cv2.VideoCapture(info.path)
    if not cap.isOpened():
        raise TrackError(f"OpenCV could not open {info.path}")
    start_frame = round(params.start * info.fps)
    end_frame = round(params.end * info.fps) if params.end is not None else None
    cap.set(cv2.CAP_PROP_POS_FRAMES, start_frame)
    detections: list[Detection] = []
    frame = start_frame
    try:
        while end_frame is None or frame <= end_frame:
            ok, img = cap.read()
            if not ok:
                break
            if (frame - start_frame) % params.step == 0:
                if scale != 1.0:
                    img = cv2.resize(img, (aw, ah))
                if not detections:
                    tracker.init(img, (sx * scale, sy * scale,
                                       sw * scale, sh * scale))
                    detections.append(Detection(frame, frame / info.fps,
                                                (sx, sy, sw, sh), 1.0))
                else:
                    ok, box = tracker.update(img)
                    if ok:
                        x, y, w, h = (v / scale for v in box)
                        detections.append(Detection(
                            frame, frame / info.fps, (x, y, w, h), 1.0))
                    else:
                        detections.append(Detection(
                            frame, frame / info.fps, None, 0.0))
            frame += 1
    finally:
        cap.release()
    if not detections:
        raise TrackError("OpenCV decoded no frames in the requested range")
    return detections


# --------------------------------------------------------------------------
# MediaPipe hand backend
# --------------------------------------------------------------------------

def track_mediapipe_hand(info: VideoInfo, params: Params) -> list[Detection]:
    try:
        import mediapipe as mp
        import numpy as np
    except ImportError as exc:
        raise TrackError("backend 'mediapipe' needs mediapipe + numpy "
                         "(pip install mediapipe), or seed the hand with "
                         "--bbox and use --backend template/opencv") from exc
    aw, ah, _ = analysis_size(info, params.analysis_width)
    hands = mp.solutions.hands.Hands(
        static_image_mode=False, max_num_hands=params.hand_index + 1,
        min_detection_confidence=params.min_confidence,
        min_tracking_confidence=params.min_confidence)
    detections: list[Detection] = []
    try:
        for frame, time, raw in ffmpeg_frames(info, params, aw, ah, "rgb24"):
            img = np.frombuffer(raw, dtype=np.uint8).reshape(ah, aw, 3)
            result = hands.process(img)
            landmarks = result.multi_hand_landmarks or []
            if params.hand_index >= len(landmarks):
                detections.append(Detection(frame, time, None, 0.0))
                continue
            points = [(lm.x * info.width, lm.y * info.height)
                      for lm in landmarks[params.hand_index].landmark]
            score = 1.0
            if result.multi_handedness:
                score = float(result.multi_handedness[params.hand_index]
                              .classification[0].score)
            xs = [p[0] for p in points]
            ys = [p[1] for p in points]
            pad_x = (max(xs) - min(xs)) * params.bbox_padding
            pad_y = (max(ys) - min(ys)) * params.bbox_padding
            x = max(0.0, min(xs) - pad_x)
            y = max(0.0, min(ys) - pad_y)
            w = min(info.width - x, max(xs) - min(xs) + 2 * pad_x)
            h = min(info.height - y, max(ys) - min(ys) + 2 * pad_y)
            if params.hand_landmark == "palm":
                anchor_pts = [points[i] for i in PALM_LANDMARKS]
                ax = sum(p[0] for p in anchor_pts) / len(anchor_pts)
                ay = sum(p[1] for p in anchor_pts) / len(anchor_pts)
            else:
                ax, ay = points[HAND_LANDMARKS[params.hand_landmark]]
            # Centre the box on the chosen landmark so --anchor center
            # follows that point, keeping the landmark-derived size.
            x = min(max(ax - w / 2, 0.0), info.width - w)
            y = min(max(ay - h / 2, 0.0), info.height - h)
            detections.append(Detection(frame, time, (x, y, w, h), score))
    finally:
        hands.close()
    return detections


# --------------------------------------------------------------------------
# Post-processing: gap fill, smoothing, keyframe reduction
# --------------------------------------------------------------------------

def fill_gaps(detections: list[Detection], max_gap: int) -> list[Detection]:
    """Linearly interpolate lost runs of at most ``max_gap`` frames."""
    out = list(detections)
    i = 0
    while i < len(out):
        if out[i].visible:
            i += 1
            continue
        j = i
        while j < len(out) and not out[j].visible:
            j += 1
        prev = out[i - 1] if i > 0 else None
        nxt = out[j] if j < len(out) else None
        if prev and nxt and (nxt.frame - prev.frame) <= max_gap:
            for k in range(i, j):
                t = (out[k].frame - prev.frame) / (nxt.frame - prev.frame)
                bbox = tuple(a + (b - a) * t
                             for a, b in zip(prev.bbox, nxt.bbox))
                out[k] = Detection(out[k].frame, out[k].time, bbox,
                                   min(prev.confidence, nxt.confidence),
                                   interpolated=True)
        i = j
    return out


def smooth(detections: list[Detection], window: int) -> list[Detection]:
    """Centred moving average over visible runs (window in samples)."""
    if window <= 1:
        return detections
    if window % 2 == 0:
        window += 1
    half = window // 2
    out: list[Detection] = []
    for i, det in enumerate(detections):
        if not det.visible:
            out.append(det)
            continue
        lo = i
        while lo > 0 and detections[lo - 1].visible:
            lo -= 1
        hi = i
        while hi < len(detections) - 1 and detections[hi + 1].visible:
            hi += 1

        # Shrink the window symmetrically at run boundaries so edge
        # samples are not dragged toward the interior (the seed
        # keyframe must stay exactly where the user put it).
        radius = min(half, i - lo, hi - i)
        run = detections[i - radius:i + radius + 1]
        bbox = tuple(sum(d.bbox[c] for d in run) / len(run) for c in range(4))
        out.append(Detection(det.frame, det.time, bbox, det.confidence,
                             det.interpolated))
    return out


def reduce_keyframes(detections: list[Detection], epsilon: float,
                     max_interval: int) -> list[Detection]:
    """Keep a sample when it moved/resized enough, visibility flips, or the
    maximum interval since the last kept keyframe is reached. First and
    last sample of every visible run are always kept."""
    kept: list[Detection] = []
    last_kept: Detection | None = None
    for i, det in enumerate(detections):
        prev = detections[i - 1] if i else None
        nxt = detections[i + 1] if i + 1 < len(detections) else None
        boundary = (prev is None or prev.visible != det.visible
                    or nxt is None or nxt.visible != det.visible)
        keep = boundary or last_kept is None
        if not keep and det.visible and last_kept is not None and last_kept.visible:
            dx = (det.bbox[0] + det.bbox[2] / 2) - (last_kept.bbox[0] + last_kept.bbox[2] / 2)
            dy = (det.bbox[1] + det.bbox[3] / 2) - (last_kept.bbox[1] + last_kept.bbox[3] / 2)
            dw = abs(det.bbox[2] - last_kept.bbox[2])
            dh = abs(det.bbox[3] - last_kept.bbox[3])
            keep = math.hypot(dx, dy) > epsilon or max(dw, dh) > epsilon
        if not keep and max_interval > 0 and last_kept is not None:
            keep = det.frame - last_kept.frame >= max_interval
        if keep:
            kept.append(det)
            last_kept = det
    return kept


def segments(detections: list[Detection]) -> list[dict]:
    out: list[dict] = []
    for det in detections:
        if out and out[-1]["visible"] == det.visible:
            out[-1]["end_frame"] = det.frame
            out[-1]["end_time"] = round(det.time, 6)
        else:
            out.append({"visible": det.visible,
                        "start_frame": det.frame, "end_frame": det.frame,
                        "start_time": round(det.time, 6),
                        "end_time": round(det.time, 6)})
    return out


# --------------------------------------------------------------------------
# Output
# --------------------------------------------------------------------------

def keyframe_dict(det: Detection, info: VideoInfo, anchor: str) -> dict:
    entry: dict = {"frame": det.frame, "time": round(det.time, 6),
                   "visible": det.visible,
                   "confidence": round(det.confidence, 4),
                   "interpolated": det.interpolated}
    if det.visible:
        x, y, w, h = det.bbox
        ax_ratio, ay_ratio = ANCHORS[anchor]
        entry.update({
            "x": round(x / info.width, 6), "y": round(y / info.height, 6),
            "w": round(w / info.width, 6), "h": round(h / info.height, 6),
            "cx": round((x + w / 2) / info.width, 6),
            "cy": round((y + h / 2) / info.height, 6),
            "anchor_x": round((x + w * ax_ratio) / info.width, 6),
            "anchor_y": round((y + h * ay_ratio) / info.height, 6),
            "bbox_px": [round(v, 2) for v in det.bbox],
        })
    return entry


def mlt_rect_keyframes(keyframes: list[Detection]) -> str:
    """Kdenlive/MLT animated-rect string; invisible frames get opacity 0
    and repeat the last known rect so interpolation stays sane."""
    parts = []
    last = (0.0, 0.0, 0.0, 0.0)
    for det in keyframes:
        if det.visible:
            last = det.bbox
            opacity = 1
        else:
            opacity = 0
        x, y, w, h = (round(v) for v in last)
        parts.append(f"{det.frame}={x} {y} {w} {h} {opacity}")
    return ";".join(parts)


def resolve_backend(params: Params) -> str:
    if params.backend != "auto":
        return params.backend
    if params.mode == "hand" and params.bbox is None:
        return "mediapipe"
    try:
        import cv2  # noqa: F401
        return "opencv"
    except ImportError:
        return "template"


def validate_params(params: Params) -> None:
    """Reject values outside the ranges manifest.json advertises, so the
    CLI and the manifest cannot silently disagree (and NaN cannot slip
    through comparisons, which are all False for NaN)."""
    ranges = [
        ("--step", params.step, 1, 60),
        ("--analysis-width", params.analysis_width, 0, 7680),
        ("--search-radius", params.search_radius, 8, 1024),
        ("--min-confidence", params.min_confidence, 0.0, 1.0),
        ("--max-gap", params.max_gap, 0, 600),
        ("--smoothing", params.smoothing, 1, 61),
        ("--epsilon", params.epsilon, 0.0, 200.0),
        ("--max-keyframe-interval", params.max_keyframe_interval, 0, 3600),
        ("--hand-index", params.hand_index, 0, 3),
        ("--bbox-padding", params.bbox_padding, 0.0, 2.0),
        ("--template-update", params.template_update, 0.0, 0.5),
    ]
    for name, value, lo, hi in ranges:
        if not math.isfinite(value) or not lo <= value <= hi:
            raise TrackError(f"{name} must be within {lo}..{hi}")
    if not math.isfinite(params.start) or params.start < 0:
        raise TrackError("--start must be a finite number >= 0")
    if params.end is not None and (not math.isfinite(params.end)
                                   or params.end <= params.start):
        raise TrackError("--end must be greater than --start")


def run(params: Params) -> dict:
    validate_params(params)
    info = probe(params.input)
    backend = resolve_backend(params)
    if backend == "mediapipe":
        if params.mode != "hand":
            raise TrackError("backend 'mediapipe' only tracks hands; "
                             "use --mode hand or another backend")
        raw = track_mediapipe_hand(info, params)
    elif backend == "opencv":
        raw = track_opencv(info, params)
    elif backend == "template":
        raw = track_template(info, params)
    else:
        raise TrackError(f"unknown backend: {backend}")
    if not raw:
        raise TrackError("no frames analysed in the requested range")

    filled = fill_gaps(raw, params.max_gap)
    smoothed = smooth(filled, params.smoothing)
    keyframes = reduce_keyframes(smoothed, params.epsilon,
                                 params.max_keyframe_interval)
    visible = [d for d in smoothed if d.visible]
    return {
        "schema": SCHEMA,
        "script": {"id": SCRIPT_ID, "version": SCRIPT_VERSION},
        "source": {"path": info.path, "width": info.width,
                   "height": info.height, "fps": round(info.fps, 6),
                   "duration": round(info.duration, 6),
                   "frame_count": info.frame_count},
        "mode": params.mode,
        "backend": backend,
        "anchor": params.anchor,
        "params": {
            "bbox": list(params.bbox) if params.bbox else None,
            "bbox_normalized": params.bbox_normalized,
            "start": params.start, "end": params.end, "step": params.step,
            "analysis_width": params.analysis_width,
            "search_radius": params.search_radius,
            "min_confidence": params.min_confidence,
            "max_gap": params.max_gap, "smoothing": params.smoothing,
            "epsilon": params.epsilon,
            "max_keyframe_interval": params.max_keyframe_interval,
            "hand_landmark": params.hand_landmark,
            "hand_index": params.hand_index,
            "bbox_padding": params.bbox_padding,
            "tracker": params.tracker,
            "template_update": params.template_update,
        },
        "stats": {
            "samples": len(smoothed),
            "visible_samples": len(visible),
            "interpolated_samples": sum(d.interpolated for d in smoothed),
            "keyframes": len(keyframes),
            "mean_confidence": round(
                sum(d.confidence for d in visible) / len(visible), 4)
            if visible else 0.0,
        },
        "segments": segments(smoothed),
        "keyframes": [keyframe_dict(d, info, params.anchor) for d in keyframes],
        "mlt_rect_keyframes": mlt_rect_keyframes(keyframes),
    }


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def parse_bbox(text: str) -> tuple[float, float, float, float]:
    try:
        values = tuple(float(v) for v in text.split(","))
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"bbox must be x,y,w,h numbers, got: {text!r}")
    if len(values) != 4:
        raise argparse.ArgumentTypeError(
            f"bbox must have 4 values x,y,w,h, got: {text!r}")
    if not all(math.isfinite(v) for v in values):
        raise argparse.ArgumentTypeError(
            f"bbox values must be finite numbers, got: {text!r}")
    return values  # type: ignore[return-value]


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="track-object",
        description="Track a hand or object and write keyframes as JSON. "
                    "See README.md / manifest.json for every parameter.")
    p.add_argument("input", help="input video file")
    p.add_argument("-o", "--output",
                   help="output JSON path (default: <input>.track.json; "
                        "'-' writes to stdout)")
    p.add_argument("--mode", choices=("object", "hand"), default="object")
    p.add_argument("--backend", choices=("auto", "mediapipe", "opencv", "template"),
                   default="auto")
    p.add_argument("--bbox", type=parse_bbox, metavar="X,Y,W,H",
                   help="seed box at --start; pixels, or 0..1 values are "
                        "treated as normalized (see --bbox-normalized)")
    p.add_argument("--bbox-normalized", action="store_true",
                   help="force --bbox values to be read as 0..1 fractions")
    p.add_argument("--start", type=float, default=0.0, help="start time, seconds")
    p.add_argument("--end", type=float, default=None, help="end time, seconds")
    p.add_argument("--step", type=int, default=1,
                   help="analyse every Nth frame (default 1)")
    p.add_argument("--analysis-width", type=int, default=640,
                   help="downscale frames to this width for analysis; "
                        "0 = native resolution (default 640)")
    p.add_argument("--search-radius", type=int, default=96,
                   help="template backend: search window radius around the "
                        "last position, analysis px (default 96)")
    p.add_argument("--min-confidence", type=float, default=0.45,
                   help="below this score the target counts as lost (0..1)")
    p.add_argument("--max-gap", type=int, default=12,
                   help="interpolate lost runs up to this many frames")
    p.add_argument("--smoothing", type=int, default=5,
                   help="moving-average window in samples; 1 disables")
    p.add_argument("--epsilon", type=float, default=2.0,
                   help="keyframe reduction: keep a keyframe when the centre "
                        "or size moved more than this many source px")
    p.add_argument("--max-keyframe-interval", type=int, default=0,
                   help="force a keyframe at least every N frames (0 = off)")
    p.add_argument("--anchor", choices=sorted(ANCHORS), default="center",
                   help="point of the box reported as anchor_x/anchor_y")
    p.add_argument("--hand-landmark",
                   choices=("palm", "wrist", "index_tip", "thumb_tip"),
                   default="palm", help="mediapipe: point the box centres on")
    p.add_argument("--hand-index", type=int, default=0,
                   help="mediapipe: which detected hand to follow")
    p.add_argument("--bbox-padding", type=float, default=0.15,
                   help="mediapipe: grow the landmark box by this ratio")
    p.add_argument("--tracker", choices=("csrt", "kcf", "mosse"), default="csrt",
                   help="opencv tracker algorithm")
    p.add_argument("--template-update", type=float, default=0.0,
                   help="template backend: adapt the template toward each "
                        "match by this rate, 0..0.5 (0 = fixed template)")
    p.add_argument("--dry-run", action="store_true",
                   help="validate input/parameters and print the plan as "
                        "JSON without tracking")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    params = Params(
        input=args.input, output=args.output, mode=args.mode,
        backend=args.backend, bbox=args.bbox,
        bbox_normalized=args.bbox_normalized, start=args.start, end=args.end,
        step=args.step, analysis_width=args.analysis_width,
        search_radius=args.search_radius, min_confidence=args.min_confidence,
        max_gap=args.max_gap, smoothing=args.smoothing, epsilon=args.epsilon,
        max_keyframe_interval=args.max_keyframe_interval, anchor=args.anchor,
        hand_landmark=args.hand_landmark, hand_index=args.hand_index,
        bbox_padding=args.bbox_padding, tracker=args.tracker,
        template_update=args.template_update)
    try:
        validate_params(params)
        if args.dry_run:
            info = probe(params.input)
            print(json.dumps({
                "dry_run": True, "backend": resolve_backend(params),
                "mode": params.mode,
                "source": {"path": info.path, "width": info.width,
                           "height": info.height, "fps": round(info.fps, 6),
                           "duration": round(info.duration, 6)},
                "seed_bbox_px": list(seed_bbox_px(params, info))
                if params.bbox else None,
            }, indent=2))
            return 0
        result = run(params)
    except TrackError as exc:
        print(f"track-object: error: {exc}", file=sys.stderr)
        return 1

    output = params.output or f"{params.input}.track.json"
    try:
        text = json.dumps(result, indent=2, allow_nan=False)
        if output == "-":
            print(text)
        else:
            Path(output).write_text(text + "\n", encoding="utf-8")
            print(json.dumps({"output": output, "backend": result["backend"],
                              **result["stats"]}))
    except (OSError, ValueError) as exc:
        print(f"track-object: error: cannot write output: {exc}",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
