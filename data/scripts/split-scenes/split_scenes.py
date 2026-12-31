#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Split a video into scenes using FFmpeg scene-change detection.

Part of the mcplive Fase 18 script library (Python scripts inside the
editor). This script is intentionally standalone and dependency-free
(Python 3 standard library only): the editor, the MCP layer, or a human
in a terminal can all invoke it the same way.

Detection uses FFmpeg's ``scene`` score: every frame gets a score in
[0, 1] describing how different it is from the previous frame, and
frames scoring above ``--threshold`` become cut points. The resulting
scene list is always printed to stdout as JSON (logs go to stderr), so
callers never have to parse human-oriented output.

Examples:
    # Detect only, print the scene list as JSON, write nothing:
    split_scenes.py clip.mp4 --detect-only

    # Split into scene_001.mp4, scene_002.mp4, ... in ./scenes:
    split_scenes.py clip.mp4 --output-dir scenes

    # More sensitive detection, no scene shorter than 2 seconds,
    # fast stream-copy cuts instead of re-encoding:
    split_scenes.py clip.mp4 --threshold 0.25 --min-scene-duration 2 \\
        --copy-streams

See README.md in this directory for the full parameter reference and
the JSON output schema, and manifest.json for the machine-readable
parameter declarations used by the editor UI.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path

SCHEMA_VERSION = 1
TOOL_NAME = "split-scenes"
TOOL_VERSION = "1.0.0"

# Frame header lines emitted by ffmpeg's metadata=print filter look like:
#   frame:12  pts:12288   pts_time:0.48
# followed by key=value lines such as:
#   lavfi.scene_score=0.913254
_FRAME_RE = re.compile(r"^frame:\d+\s+pts:\d+\s+pts_time:([0-9]+(?:\.[0-9]*)?)\s*$")
_SCORE_RE = re.compile(r"^lavfi\.scene_score=([0-9]+(?:\.[0-9]*)?)\s*$")


class SplitScenesError(RuntimeError):
    """A user-facing failure (bad input, missing tool, ffmpeg error)."""


@dataclass(frozen=True)
class Cut:
    """A detected scene change: a new scene starts at ``time`` seconds."""

    time: float
    score: float


@dataclass(frozen=True)
class Scene:
    index: int  # 1-based
    start: float  # seconds, inclusive
    end: float  # seconds, exclusive (== next scene start, or duration)
    score: float | None  # scene score of the cut that opened it; None for #1

    @property
    def duration(self) -> float:
        return self.end - self.start


@dataclass(frozen=True)
class MediaInfo:
    duration: float
    width: int | None
    height: int | None
    fps: float | None
    video_codec: str | None
    has_audio: bool


# ---------------------------------------------------------------------------
# Pure helpers (unit-tested in test_split_scenes.py)
# ---------------------------------------------------------------------------

def parse_scene_metadata(text: str) -> list[Cut]:
    """Parse ffmpeg ``metadata=print`` output into scene cuts.

    Only frames carrying a ``lavfi.scene_score`` line are returned, in
    file order. Malformed or unrelated lines are ignored so that extra
    metadata keys never break parsing.
    """
    cuts: list[Cut] = []
    pending_time: float | None = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        frame_match = _FRAME_RE.match(line)
        if frame_match:
            pending_time = float(frame_match.group(1))
            continue
        score_match = _SCORE_RE.match(line)
        if score_match and pending_time is not None:
            cuts.append(Cut(time=pending_time, score=float(score_match.group(1))))
            pending_time = None
    return cuts


def build_scenes(cuts: list[Cut], duration: float,
                 min_scene_duration: float = 0.0) -> list[Scene]:
    """Turn raw cuts into a gapless scene list covering [0, duration].

    Cuts at (or before) 0 and at (or after) ``duration`` are dropped.
    When ``min_scene_duration`` > 0, a cut that would close a scene
    shorter than that is skipped (the earlier scene keeps growing), and
    a trailing scene shorter than the minimum is merged into the
    previous one. The first scene always starts at 0, even if no cut
    was detected at all.
    """
    if duration <= 0:
        raise SplitScenesError(f"media duration must be positive, got {duration}")

    accepted: list[Cut] = []
    scene_start = 0.0
    for cut in sorted(cuts, key=lambda c: c.time):
        if cut.time <= 0.0 or cut.time >= duration:
            continue
        if accepted and cut.time <= accepted[-1].time:
            continue
        if cut.time - scene_start < min_scene_duration:
            continue
        accepted.append(cut)
        scene_start = cut.time

    # A too-short tail merges into the previous scene.
    while accepted and duration - accepted[-1].time < min_scene_duration:
        accepted.pop()

    boundaries: list[tuple[float, float | None]] = [(0.0, None)]
    boundaries.extend((cut.time, cut.score) for cut in accepted)

    scenes: list[Scene] = []
    for i, (start, score) in enumerate(boundaries):
        end = boundaries[i + 1][0] if i + 1 < len(boundaries) else duration
        scenes.append(Scene(index=i + 1, start=start, end=end, score=score))
    return scenes


def scene_filename(prefix: str, index: int, total: int, container: str) -> str:
    """``scene_001.mp4`` style name; padding grows with the scene count."""
    width = max(3, len(str(total)))
    return f"{prefix}_{index:0{width}d}.{container.lstrip('.')}"


def _round(value: float) -> float:
    return round(value, 6)


# ---------------------------------------------------------------------------
# ffmpeg / ffprobe plumbing
# ---------------------------------------------------------------------------

def _require_tool(name: str, override: str | None) -> str:
    path = override or shutil.which(name)
    if not path:
        raise SplitScenesError(
            f"{name} not found in PATH; install FFmpeg or pass --{name} PATH")
    return path


def _run(cmd: list[str], what: str, timeout: float = 3600) -> subprocess.CompletedProcess[str]:
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired as exc:
        raise SplitScenesError(f"{what} timed out after {timeout:g}s") from exc
    if proc.returncode != 0:
        tail = "\n".join((proc.stderr or "").strip().splitlines()[-5:])
        raise SplitScenesError(f"{what} failed (exit {proc.returncode}):\n{tail}")
    return proc


def probe_media(ffprobe: str, input_path: Path) -> MediaInfo:
    proc = _run(
        [ffprobe, "-v", "error", "-show_format", "-show_streams",
         "-of", "json", str(input_path)],
        "ffprobe")
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise SplitScenesError(f"could not parse ffprobe output: {exc}") from exc

    streams = data.get("streams", [])
    video = next((s for s in streams if s.get("codec_type") == "video"), None)
    if video is None:
        raise SplitScenesError(f"no video stream found in {input_path}")

    duration_raw = (data.get("format") or {}).get("duration") or video.get("duration")
    try:
        duration = float(duration_raw)
    except (TypeError, ValueError) as exc:
        raise SplitScenesError(
            f"could not determine duration of {input_path}") from exc

    fps: float | None = None
    rate = video.get("avg_frame_rate") or video.get("r_frame_rate") or ""
    if "/" in rate:
        num, _, den = rate.partition("/")
        try:
            if float(den) != 0:
                fps = float(num) / float(den)
        except ValueError:
            fps = None

    return MediaInfo(
        duration=duration,
        width=video.get("width"),
        height=video.get("height"),
        fps=fps,
        video_codec=video.get("codec_name"),
        has_audio=any(s.get("codec_type") == "audio" for s in streams),
    )


def detect_cuts(ffmpeg: str, input_path: Path, threshold: float) -> list[Cut]:
    """Run ffmpeg scene detection and return cuts above ``threshold``."""
    with tempfile.TemporaryDirectory(prefix="split-scenes-") as tmp:
        metadata_file = Path(tmp) / "scene-metadata.txt"
        # The metadata file path is ours (no user input), but escape the
        # filter-graph separators anyway so odd TMPDIRs cannot break it.
        escaped = str(metadata_file).replace("\\", "\\\\").replace(":", "\\:")
        escaped = escaped.replace("'", "\\'")
        video_filter = (
            f"select='gt(scene,{threshold})',"
            f"metadata=print:file='{escaped}'")
        _run(
            [ffmpeg, "-v", "error", "-i", str(input_path),
             "-filter:v", video_filter, "-an", "-f", "null", "-"],
            "ffmpeg scene detection")
        text = metadata_file.read_text(encoding="utf-8", errors="replace")
    return parse_scene_metadata(text)


def split_scene(ffmpeg: str, input_path: Path, scene: Scene, output_path: Path,
                *, copy_streams: bool, crf: int, preset: str,
                include_audio: bool, has_audio: bool, overwrite: bool) -> None:
    cmd = [ffmpeg, "-v", "error", "-y" if overwrite else "-n",
           "-ss", f"{scene.start:.6f}", "-to", f"{scene.end:.6f}",
           "-i", str(input_path)]
    if copy_streams:
        # Fast, lossless, but cuts snap to keyframes: a scene file may
        # start slightly before the detected cut. Documented in README.
        cmd += ["-c", "copy"]
        if not include_audio:
            cmd += ["-an"]
    else:
        cmd += ["-c:v", "libx264", "-crf", str(crf), "-preset", preset]
        if include_audio and has_audio:
            cmd += ["-c:a", "aac"]
        else:
            cmd += ["-an"]
    cmd += ["-avoid_negative_ts", "make_zero", str(output_path)]
    _run(cmd, f"ffmpeg split of scene {scene.index}")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="split_scenes.py",
        description="Detect scene changes with FFmpeg and split a video "
                    "into one file per scene. The scene list is printed "
                    "to stdout as JSON.")
    parser.add_argument("input", help="input video file")
    parser.add_argument(
        "--threshold", type=float, default=0.4, metavar="0..1",
        help="scene-score threshold for a cut (default: 0.4; lower = "
             "more, smaller scenes)")
    parser.add_argument(
        "--min-scene-duration", type=float, default=1.0, metavar="SECONDS",
        help="merge scenes shorter than this into their neighbour "
             "(default: 1.0; 0 disables merging)")
    parser.add_argument(
        "--output-dir", default=".",
        help="directory for the scene files (default: current directory)")
    parser.add_argument(
        "--prefix", default="scene",
        help="output filename prefix (default: scene -> scene_001.mp4)")
    parser.add_argument(
        "--container", default="mp4",
        help="output container/extension (default: mp4)")
    parser.add_argument(
        "--detect-only", action="store_true",
        help="only detect and report scenes as JSON; write no video files")
    parser.add_argument(
        "--copy-streams", action="store_true",
        help="stream-copy instead of re-encoding: fast and lossless, "
             "but cuts snap to the nearest keyframe")
    parser.add_argument(
        "--crf", type=int, default=18,
        help="libx264 CRF when re-encoding (default: 18)")
    parser.add_argument(
        "--preset", default="medium",
        choices=("ultrafast", "superfast", "veryfast", "faster", "fast",
                 "medium", "slow", "slower", "veryslow", "placebo"),
        help="libx264 preset when re-encoding (default: medium)")
    parser.add_argument(
        "--no-audio", action="store_true",
        help="drop the audio track from the scene files")
    parser.add_argument(
        "--overwrite", action="store_true",
        help="overwrite existing scene files (default: refuse)")
    parser.add_argument(
        "--json", dest="json_path", metavar="PATH",
        help="also write the JSON report to this file")
    parser.add_argument("--ffmpeg", metavar="PATH",
                        help="ffmpeg binary (default: from PATH)")
    parser.add_argument("--ffprobe", metavar="PATH",
                        help="ffprobe binary (default: from PATH)")
    parser.add_argument("--version", action="version",
                        version=f"{TOOL_NAME} {TOOL_VERSION}")
    return parser


def validate_args(args: argparse.Namespace, parser: argparse.ArgumentParser) -> None:
    if not 0.0 < args.threshold <= 1.0:
        parser.error("--threshold must be in (0, 1]")
    if not math.isfinite(args.min_scene_duration) \
            or args.min_scene_duration < 0:
        parser.error("--min-scene-duration must be a finite number >= 0")
    if not 0 <= args.crf <= 51:
        parser.error("--crf must be in [0, 51]")
    if not re.fullmatch(r"[A-Za-z0-9._-]+", args.prefix):
        parser.error("--prefix may only contain letters, digits, '.', '_' and '-'")
    if not re.fullmatch(r"[A-Za-z0-9]+", args.container.lstrip(".")):
        parser.error("--container must be a plain extension such as mp4 or mkv")


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    validate_args(args, parser)

    input_path = Path(args.input)
    if not input_path.is_file():
        print(f"error: input file not found: {input_path}", file=sys.stderr)
        return 1

    try:
        ffmpeg = _require_tool("ffmpeg", args.ffmpeg)
        ffprobe = _require_tool("ffprobe", args.ffprobe)
        info = probe_media(ffprobe, input_path)
        cuts = detect_cuts(ffmpeg, input_path, args.threshold)
        scenes = build_scenes(cuts, info.duration, args.min_scene_duration)

        output_dir = Path(args.output_dir)
        scene_entries = []
        for scene in scenes:
            output_file: str | None = None
            if not args.detect_only:
                output_file = scene_filename(
                    args.prefix, scene.index, len(scenes), args.container)
            scene_entries.append({
                "index": scene.index,
                "start": _round(scene.start),
                "end": _round(scene.end),
                "duration": _round(scene.duration),
                "score": _round(scene.score) if scene.score is not None else None,
                "output_file": output_file,
            })

        if not args.detect_only:
            output_dir.mkdir(parents=True, exist_ok=True)
            planned = [output_dir / entry["output_file"] for entry in scene_entries]
            if not args.overwrite:
                existing = [str(p) for p in planned if p.exists()]
                if existing:
                    raise SplitScenesError(
                        "refusing to overwrite existing file(s): "
                        + ", ".join(existing)
                        + " (pass --overwrite to replace them)")
            for scene, output_path in zip(scenes, planned):
                print(f"scene {scene.index}/{len(scenes)}: "
                      f"{scene.start:.3f}s-{scene.end:.3f}s -> {output_path}",
                      file=sys.stderr)
                existed_before = output_path.exists()
                try:
                    split_scene(
                        ffmpeg, input_path, scene, output_path,
                        copy_streams=args.copy_streams, crf=args.crf,
                        preset=args.preset, include_audio=not args.no_audio,
                        has_audio=info.has_audio, overwrite=args.overwrite)
                except SplitScenesError:
                    # Do not leave a 0-byte/partial scene file behind; it
                    # would block the next run (refusing to overwrite).
                    if not existed_before and output_path.exists():
                        output_path.unlink()
                    raise
    except SplitScenesError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    report = {
        "schema_version": SCHEMA_VERSION,
        "tool": TOOL_NAME,
        "tool_version": TOOL_VERSION,
        "input": {
            "path": str(input_path),
            "duration": _round(info.duration),
            "width": info.width,
            "height": info.height,
            "fps": _round(info.fps) if info.fps is not None else None,
            "video_codec": info.video_codec,
            "has_audio": info.has_audio,
        },
        "parameters": {
            "threshold": args.threshold,
            "min_scene_duration": args.min_scene_duration,
            "detect_only": args.detect_only,
            "copy_streams": args.copy_streams,
            "container": args.container.lstrip("."),
            "prefix": args.prefix,
            "output_dir": None if args.detect_only else str(output_dir),
            "include_audio": not args.no_audio,
            "crf": None if args.copy_streams else args.crf,
            "preset": None if args.copy_streams else args.preset,
        },
        "scene_count": len(scene_entries),
        "scenes": scene_entries,
    }
    text = json.dumps(report, indent=2)
    if args.json_path:
        Path(args.json_path).write_text(text + "\n", encoding="utf-8")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
