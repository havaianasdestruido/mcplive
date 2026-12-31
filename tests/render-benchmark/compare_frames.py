#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kdenlive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Compare every frame of a rendered video against golden frames or a reference video.

This is the frame-level half of the render benchmark / CI golden-frame check
(Phase 16): a short test project is rendered (e.g. 5 s) and *all* of its
frames are compared against a known-good reference, so a rendering regression
that only shows up for a few frames cannot slip through a spot check.

The reference is either

* a directory of golden frames (PNG, as written by ``--write-golden``), or
* another video file (MP4/MKV/...), compared frame by frame in decode order.

Frames are extracted with ffmpeg and decoded to packed ``rgb24``; the metrics
below are therefore computed in RGB space, whatever the source pixel format
or codec was.  Per frame we report:

* ``mae``      mean absolute error per channel sample, 0..255
* ``mse``      mean squared error per channel sample
* ``psnr_db``  peak signal-to-noise ratio in dB (``null`` in JSON when the
               frames are identical, i.e. PSNR is infinite)
* ``diff_pct`` percentage of pixels where at least one channel differs by
               more than ``--pixel-threshold``
* ``ssim``     structural similarity from ffmpeg's ``ssim`` filter, when that
               filter is available (``null`` otherwise; see ``--no-ssim``)

A frame is *divergent* when any enabled tolerance is exceeded.  The process
exit code is meant to be used directly as a CI gate:

* ``0``  every compared frame is within tolerance (and frame counts match)
* ``1``  divergence: a frame exceeded a tolerance, the frame counts differ,
         or the frame sizes differ
* ``2``  usage / I/O error (missing file, ffmpeg failure, no frames, ...)

Dependencies: ffmpeg + ffprobe and the Python 3 standard library.  Pillow is
used when importable because it makes the per-frame metrics much faster, but
it is optional: the pure-stdlib fallback computes exactly the same numbers
(``--no-pil`` forces the fallback, e.g. to keep CI machines comparable).

Examples
--------
Generate the golden frames once from a known-good render::

    compare_frames.py --write-golden tests/render-benchmark/golden/test5s reference.mp4

Check a fresh render against them in CI, keeping a machine-readable report::

    compare_frames.py rendered.mp4 --golden-dir tests/render-benchmark/golden/test5s \\
        --json frame-report.json

Compare two renders directly, with stricter tolerances::

    compare_frames.py rendered.mp4 reference.mp4 --max-mae 0.5 --min-psnr 45 \\
        --max-diff-pct 0.1 --min-ssim 0.995

Disable a single tolerance by passing ``inf`` / ``-inf`` with ``=`` (e.g.
``--max-mae inf``, ``--min-psnr=-inf``); the metric is still measured
and reported (in JSON, disabled tolerances appear as the strings
``"inf"`` / ``"-inf"``, since JSON has no infinity literal).

Default tolerances are chosen for a re-render of the same timeline with
the same render profile (minor codec noise passes, a changed effect /
wrong frame / colour shift does not).  They were calibrated against a
second-generation x264 encode of ffmpeg's ``testsrc2`` (crf 18 -> 23 at
1280x720, crf 12 -> 23 at 320x240), which measures MAE <= 0.79,
PSNR >= 39 dB, diff%% <= 1.9%% and SSIM >= 0.949: every default keeps
headroom over that noise floor, while a single inverted frame or a
different picture exceeds all four by orders of magnitude.  A small
localised change (well under ~2%% of pixels in a frame) can still slip
through all four, so tighten the tolerances when the render pipeline is
expected to be bit-exact, and calibrate them from a known-good re-render
on the CI machine before treating a failure as a regression.
"""

import argparse
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
from collections import Counter
from pathlib import Path

SCHEMA_VERSION = 1
IMAGE_EXTENSIONS = {".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff"}
MANIFEST_NAME = "golden.json"

# Defaults: tolerate lossy-codec noise, catch real regressions.
# Calibrated on second-generation x264 encodes of testsrc2 (see module
# docstring): measured noise floor MAE 0.79 / PSNR 39 dB / diff 1.9% /
# SSIM 0.949, so each default keeps headroom above codec noise alone.
DEFAULT_MAX_MAE = 2.0
DEFAULT_MIN_PSNR = 35.0
DEFAULT_PIXEL_THRESHOLD = 16
DEFAULT_MAX_DIFF_PCT = 2.5
DEFAULT_MIN_SSIM = 0.94


class CompareError(Exception):
    """Usage / I/O problem: reported on stderr, exit code 2."""


# --------------------------------------------------------------------------
# ffmpeg / ffprobe plumbing
# --------------------------------------------------------------------------


def find_tool(flag_value, env_name, default_name):
    tool = flag_value or os.environ.get(env_name) or shutil.which(default_name) or default_name
    return tool


_fps_mode_option = None


def fps_mode_args(ffmpeg):
    """``-fps_mode passthrough`` on ffmpeg >= 5.1, ``-vsync 0`` before that.

    Passthrough matters: without it ffmpeg may duplicate/drop frames to hit
    a constant frame rate, and the comparison would no longer be frame-exact.
    """
    global _fps_mode_option
    if _fps_mode_option is None:
        _fps_mode_option = ["-fps_mode", "passthrough"]
        try:
            out = subprocess.run(
                [ffmpeg, "-version"], capture_output=True, text=True, timeout=30
            ).stdout
            match = re.search(r"ffmpeg version (\d+)\.(\d+)", out)
            if match and (int(match.group(1)), int(match.group(2))) < (5, 1):
                _fps_mode_option = ["-vsync", "0"]
        except (OSError, subprocess.SubprocessError):
            pass  # the real invocation below will surface any problem
    return list(_fps_mode_option)


def run_checked(cmd, what):
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True)
    except OSError as exc:
        raise CompareError(f"could not run {cmd[0]!r} ({what}): {exc}") from exc
    if proc.returncode != 0:
        tail = (proc.stderr or proc.stdout or "").strip().splitlines()[-5:]
        raise CompareError(f"{what} failed (exit {proc.returncode}): " + " | ".join(tail))
    return proc


def probe_video(ffprobe, path):
    """Return dict(width, height, fps, codec, nb_frames) for the first video stream."""
    cmd = [
        ffprobe, "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height,codec_name,avg_frame_rate,r_frame_rate,nb_frames",
        "-of", "json", str(path),
    ]
    proc = run_checked(cmd, f"ffprobe {path}")
    try:
        streams = json.loads(proc.stdout).get("streams") or []
    except json.JSONDecodeError as exc:
        raise CompareError(f"ffprobe returned invalid JSON for {path}: {exc}") from exc
    if not streams:
        raise CompareError(f"no video stream found in {path}")
    stream = streams[0]
    fps = None
    for key in ("avg_frame_rate", "r_frame_rate"):
        value = stream.get(key)
        if value and "/" in str(value):
            num, den = str(value).split("/", 1)
            try:
                if float(den) != 0:
                    fps = float(num) / float(den)
                    break
            except ValueError:
                pass
    nb_frames = stream.get("nb_frames")
    try:
        width, height = int(stream["width"]), int(stream["height"])
    except (KeyError, TypeError, ValueError) as exc:
        raise CompareError(f"ffprobe reported no frame size for {path}") from exc
    return {
        "width": width,
        "height": height,
        "fps": fps,
        "codec": stream.get("codec_name"),
        "nb_frames": int(nb_frames) if str(nb_frames).isdigit() else None,
    }


def png_size(path):
    """(width, height) from a PNG's IHDR, or None when it is not a PNG.

    Lets golden directories (PNG, as written by --write-golden) be size
    checked without spawning ffprobe once per frame.
    """
    try:
        with open(path, "rb") as handle:
            header = handle.read(24)
    except OSError as exc:
        raise CompareError(f"cannot read golden frame {path}: {exc}") from exc
    if len(header) < 24 or header[:8] != b"\x89PNG\r\n\x1a\n" or header[12:16] != b"IHDR":
        return None
    return (int.from_bytes(header[16:20], "big"),
            int.from_bytes(header[20:24], "big"))


def natural_sort_key(path):
    """Sort frame_2.png before frame_10.png (zero padding not required)."""
    return [int(part) if part.isdigit() else part.lower()
            for part in re.split(r"(\d+)", path.name)]


class FrameSource:
    """A video file or a directory of golden frame images.

    Both are decoded by ffmpeg to a stream of packed rgb24 frames, in order.
    Golden images are fed through ffmpeg's ``image2pipe`` demuxer in sorted
    order, which keeps the pairing independent of file naming conventions
    and needs no temporary concat list.
    """

    def __init__(self, path, ffprobe, fps_hint=None):
        self.path = Path(path)
        self.ffprobe = ffprobe
        self.fps_hint = fps_hint
        if self.path.is_dir():
            self.kind = "golden_dir"
            self.images = sorted(
                (p for p in self.path.iterdir()
                 if p.is_file() and p.suffix.lower() in IMAGE_EXTENSIONS),
                key=natural_sort_key,
            )
            if not self.images:
                raise CompareError(f"no frame images ({', '.join(sorted(IMAGE_EXTENSIONS))}) in {path}")
            info = probe_video(ffprobe, self.images[0])
            self.width, self.height = info["width"], info["height"]
            self.codec = info["codec"]
            # Every golden frame must share that size: ffmpeg's image2pipe
            # silently rescales a differently-sized image to the first
            # frame's geometry, which would compare garbage instead of
            # reporting a broken golden set.
            for image in self.images[1:]:
                size = png_size(image)
                if size is None:  # not a PNG: ask ffprobe
                    other = probe_video(ffprobe, image)
                    size = (other["width"], other["height"])
                if size != (self.width, self.height):
                    raise CompareError(
                        f"golden frame {image} is {size[0]}x{size[1]}, "
                        f"expected {self.width}x{self.height} like {self.images[0].name}")
            self.fps = fps_hint or self._manifest_fps()
            self.expected_frames = len(self.images)
        elif self.path.is_file():
            self.kind = "video"
            self.images = []
            info = probe_video(ffprobe, self.path)
            self.width, self.height = info["width"], info["height"]
            self.codec = info["codec"]
            self.fps = info["fps"]
            self.expected_frames = info["nb_frames"]
        else:
            raise CompareError(f"not found: {path}")

    def _manifest_fps(self):
        manifest = self.path / MANIFEST_NAME
        try:
            data = json.loads(manifest.read_text(encoding="utf-8"))
            fps = data.get("fps")
            return float(fps) if fps else None
        except (OSError, ValueError, TypeError):
            return None

    def describe(self):
        return {
            "path": str(self.path),
            "kind": self.kind,
            "width": self.width,
            "height": self.height,
            "fps": self.fps,
            "codec": self.codec,
            "expected_frames": self.expected_frames,
        }

    def input_args(self):
        """ffmpeg input arguments; golden dirs are read from stdin (pipe)."""
        if self.kind == "golden_dir":
            return ["-f", "image2pipe", "-framerate", str(self.fps or 30), "-i", "-"]
        return ["-i", str(self.path)]

    def feed_stdin(self, proc):
        """Thread target: stream the golden images into ffmpeg's stdin."""
        if self.kind != "golden_dir":
            return
        try:
            for image in self.images:
                with open(image, "rb") as handle:
                    shutil.copyfileobj(handle, proc.stdin, 1024 * 256)
        except (OSError, BrokenPipeError):
            pass  # ffmpeg exiting early is reported via its exit code/stderr
        finally:
            try:
                proc.stdin.close()
            except (OSError, BrokenPipeError):
                pass


class RawFrameStream:
    """Decodes a FrameSource to rgb24 frames, one ``read_frame()`` at a time."""

    def __init__(self, ffmpeg, source):
        self.source = source
        self.frame_size = source.width * source.height * 3
        self._stderr = tempfile.TemporaryFile()
        cmd = [ffmpeg, "-v", "error"]
        if source.kind != "golden_dir":
            cmd.append("-nostdin")
        cmd += source.input_args()
        cmd += ["-map", "0:v:0", "-vf", "format=rgb24"]
        cmd += fps_mode_args(ffmpeg)
        cmd += ["-f", "rawvideo", "-"]
        try:
            self.proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE if source.kind == "golden_dir" else subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=self._stderr,
            )
        except OSError as exc:
            raise CompareError(f"could not run {ffmpeg!r}: {exc}") from exc
        if source.kind == "golden_dir":
            threading.Thread(target=source.feed_stdin, args=(self.proc,), daemon=True).start()
        self.frames_read = 0

    def read_frame(self):
        """Next rgb24 frame as bytes, or None at end of stream."""
        chunks = []
        remaining = self.frame_size
        while remaining > 0:
            chunk = self.proc.stdout.read(remaining)
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
        if remaining == self.frame_size:
            return None
        if remaining > 0:
            raise CompareError(
                f"truncated frame {self.frames_read + 1} from {self.source.path} "
                f"({self.frame_size - remaining}/{self.frame_size} bytes); "
                f"ffmpeg said: {self._stderr_tail()}"
            )
        self.frames_read += 1
        return b"".join(chunks)

    def drain_count(self):
        """Count (and discard) any frames left after the paired comparison."""
        extra = 0
        while self.read_frame() is not None:
            extra += 1
        return extra

    def _stderr_tail(self):
        try:
            self._stderr.seek(0)
            lines = self._stderr.read().decode("utf-8", "replace").strip().splitlines()
            return " | ".join(lines[-5:]) if lines else "(no ffmpeg output)"
        except OSError:
            return "(stderr unavailable)"

    def close(self):
        """Wait for ffmpeg; raise CompareError if it failed."""
        try:
            self.proc.stdout.close()
        except OSError:
            pass
        try:
            returncode = self.proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            returncode = self.proc.wait()
        tail = self._stderr_tail()
        self._stderr.close()
        if returncode != 0:
            raise CompareError(
                f"ffmpeg failed decoding {self.source.path} (exit {returncode}): {tail}"
            )


# --------------------------------------------------------------------------
# Per-frame metrics
# --------------------------------------------------------------------------


def metrics_pil(frame_a, frame_b, width, height, pixel_threshold):
    from PIL import Image, ImageChops

    img_a = Image.frombytes("RGB", (width, height), frame_a)
    img_b = Image.frombytes("RGB", (width, height), frame_b)
    diff = ImageChops.difference(img_a, img_b)
    histogram = diff.histogram()  # 3 x 256 bins, one per channel
    samples = width * height * 3
    sum_abs = sum(value * count for value, count in enumerate(histogram[:256])) \
        + sum(value * count for value, count in enumerate(histogram[256:512])) \
        + sum(value * count for value, count in enumerate(histogram[512:768]))
    sum_sq = sum(value * value * count for value, count in enumerate(histogram[:256])) \
        + sum(value * value * count for value, count in enumerate(histogram[256:512])) \
        + sum(value * value * count for value, count in enumerate(histogram[512:768]))
    # A pixel counts when any channel is above the threshold: threshold each
    # channel to a binary mask and take the per-pixel maximum.
    table = [255 if value > pixel_threshold else 0 for value in range(256)]
    mask = None
    for channel in diff.split():
        binary = channel.point(table)
        mask = binary if mask is None else ImageChops.lighter(mask, binary)
    diff_pixels = mask.histogram()[255]
    return sum_abs / samples, sum_sq / samples, 100.0 * diff_pixels / (width * height)


_bias_cache = {}


def _abs_difference(frame_a, frame_b):
    """Per-sample |a-b| as bytes, using only stdlib (C-speed) operations.

    Samples are widened to 16-bit lanes inside big integers (bytearray slice
    assignment), biased by 256 per lane so the subtraction can never borrow
    across lanes, then folded back to one byte per sample.  This avoids a
    Python-level loop over millions of samples per frame while staying exact.
    """
    n = len(frame_a)
    bias = _bias_cache.get(n)
    if bias is None:
        bias = int.from_bytes(b"\x00\x01" * n, "little")
        _bias_cache.clear()
        _bias_cache[n] = bias

    def widen(frame):
        buf = bytearray(2 * n)
        buf[0::2] = frame
        return int.from_bytes(buf, "little")

    lanes = ((widen(frame_a) + bias) - widen(frame_b)).to_bytes(2 * n, "little")
    low, high = lanes[0::2], lanes[1::2]  # lane value = high*256 + low = 256 + (a-b)
    # high is 1 when a >= b (abs diff = low) and 0 when a < b (abs diff =
    # 256 - low).  (low XOR 0xFF) + 1 == 256 - low without ever carrying
    # into the next byte, because low >= 1 whenever high == 0.
    xor_mask = high.translate(bytes([0xFF, 0x00]) + bytes(254))
    plus_one = high.translate(bytes([0x01, 0x00]) + bytes(254))
    folded = (int.from_bytes(low, "little") ^ int.from_bytes(xor_mask, "little")
              ) + int.from_bytes(plus_one, "little")
    return folded.to_bytes(n, "little")


def metrics_stdlib(frame_a, frame_b, width, height, pixel_threshold):
    samples = width * height * 3
    abs_diff = _abs_difference(frame_a, frame_b)
    # Histogram of |a-b|.  Counting each value with bytes.count(int) (a C
    # memchr scan) beats Counter when the differences are small, which is
    # the realistic near-identical-render case; fall back to Counter when
    # they span the whole byte range.
    max_diff = max(abs_diff)
    if max_diff <= 96:
        histogram = {value: abs_diff.count(value) for value in range(1, max_diff + 1)}
    else:
        histogram = Counter(abs_diff)
    sum_abs = sum(value * count for value, count in histogram.items())
    sum_sq = sum(value * value * count for value, count in histogram.items())
    table = bytes(1 if value > pixel_threshold else 0 for value in range(256))
    mask = abs_diff.translate(table)
    pixels = width * height
    combined = (int.from_bytes(mask[0::3], "little")
                | int.from_bytes(mask[1::3], "little")
                | int.from_bytes(mask[2::3], "little"))
    diff_pixels = combined.to_bytes(pixels, "little").count(1)
    return sum_abs / samples, sum_sq / samples, 100.0 * diff_pixels / pixels


def frame_metrics(frame_a, frame_b, width, height, pixel_threshold, use_pil):
    """Return (mae, mse, psnr_db_or_None_if_identical, diff_pct)."""
    if frame_a == frame_b:
        return 0.0, 0.0, None, 0.0
    if use_pil:
        mae, mse, diff_pct = metrics_pil(frame_a, frame_b, width, height, pixel_threshold)
    else:
        mae, mse, diff_pct = metrics_stdlib(frame_a, frame_b, width, height, pixel_threshold)
    psnr = None if mse == 0 else 10.0 * math.log10(255.0 * 255.0 / mse)
    return mae, mse, psnr, diff_pct


# --------------------------------------------------------------------------
# SSIM via ffmpeg's ssim filter (separate decode pass, paired by frame index)
# --------------------------------------------------------------------------


def ssim_per_frame(ffmpeg, source_a, source_b):
    """List of SSIM values (one per paired frame), or None when unavailable.

    Both inputs are re-timestamped by frame index (``settb``/``setpts``) so
    frames pair up by decode order even when the two files carry different
    frame rates or time bases; without that, framesync silently repeats or
    drops frames and the SSIM values stop matching the compared frames.
    """
    with tempfile.TemporaryDirectory(prefix="compare-frames-ssim-") as tmp:
        stats = Path(tmp) / "ssim.txt"
        # stats_file is parsed by ffmpeg's filter-option parser; keep the
        # path free of characters that would need escaping there.
        stats_arg = str(stats).replace("\\", "/").replace(":", "\\:").replace("'", "\\'")
        filtergraph = (
            "[0:v]format=rgb24,settb=AVTB,setpts=N/(30*TB)[a];"
            "[1:v]format=rgb24,settb=AVTB,setpts=N/(30*TB)[b];"
            f"[a][b]ssim=stats_file='{stats_arg}':eof_action=endall"
        )
        cmd = [ffmpeg, "-v", "error"]
        # Only one input may come from stdin; two golden dirs cannot both be
        # piped, and in that case SSIM is simply unavailable.
        stdin_source = None
        for source in (source_a, source_b):
            if source.kind == "golden_dir":
                if stdin_source is not None:
                    return None
                stdin_source = source
            cmd += source.input_args()
        cmd += ["-filter_complex", filtergraph]
        cmd += fps_mode_args(ffmpeg)
        cmd += ["-f", "null", "-"]
        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE if stdin_source else subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except OSError:
            return None
        feeder = None
        if stdin_source is not None:
            feeder = threading.Thread(
                target=stdin_source.feed_stdin, args=(proc,), daemon=True)
            feeder.start()
        # Not communicate(): with stdin=PIPE it would close stdin itself and
        # race the feeder thread that streams the golden frames.
        returncode = proc.wait()
        if feeder is not None:
            feeder.join(timeout=10)
        if returncode != 0 or not stats.exists():
            return None
        values = []
        for line in stats.read_text(encoding="utf-8", errors="replace").splitlines():
            match = re.search(r"\bAll:(-?[0-9]*\.?[0-9]+)", line)  # SSIM can be negative
            if match:
                values.append(float(match.group(1)))
        return values or None


# --------------------------------------------------------------------------
# Golden-frame generation
# --------------------------------------------------------------------------


def write_golden(ffmpeg, ffprobe, reference_path, golden_dir, force):
    source = FrameSource(reference_path, ffprobe)
    if source.kind != "video":
        raise CompareError("--write-golden needs a video file as the reference")
    golden_dir = Path(golden_dir)
    golden_dir.mkdir(parents=True, exist_ok=True)
    existing = [p for p in golden_dir.iterdir()
                if p.is_file() and p.suffix.lower() in IMAGE_EXTENSIONS]
    if existing and not force:
        raise CompareError(
            f"{golden_dir} already contains {len(existing)} frame image(s); "
            "refusing to overwrite golden frames without --force"
        )
    for stale in existing:
        stale.unlink()
    pattern = str(golden_dir / "frame_%06d.png")
    cmd = [ffmpeg, "-v", "error", "-nostdin", "-y", "-i", str(source.path),
           "-map", "0:v:0"]
    cmd += fps_mode_args(ffmpeg)
    cmd += [pattern]
    run_checked(cmd, f"extracting golden frames from {source.path}")
    frames = sorted(golden_dir.glob("frame_*.png"), key=natural_sort_key)
    if not frames:
        raise CompareError(f"ffmpeg extracted no frames from {source.path}")
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "source": str(source.path),
        "width": source.width,
        "height": source.height,
        "fps": source.fps,
        "codec": source.codec,
        "frames": len(frames),
        "naming": "frame_%06d.png",
        "generated_by": "tests/render-benchmark/compare_frames.py --write-golden",
    }
    (golden_dir / MANIFEST_NAME).write_text(
        json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"wrote {len(frames)} golden frame(s) "
          f"({source.width}x{source.height}) to {golden_dir}")
    return 0


# --------------------------------------------------------------------------
# Comparison driver
# --------------------------------------------------------------------------


def divergence_reasons(metrics, tolerances):
    reasons = []
    if metrics["mae"] > tolerances["max_mae"]:
        reasons.append(f"mae {metrics['mae']:.4f} > {tolerances['max_mae']:g}")
    if metrics["psnr_db"] is not None and metrics["psnr_db"] < tolerances["min_psnr"]:
        reasons.append(f"psnr {metrics['psnr_db']:.2f} dB < {tolerances['min_psnr']:g} dB")
    if metrics["diff_pct"] > tolerances["max_diff_pct"]:
        reasons.append(
            f"diff_pct {metrics['diff_pct']:.4f}% > {tolerances['max_diff_pct']:g}% "
            f"(pixel threshold {tolerances['pixel_threshold']})")
    if metrics["ssim"] is not None and metrics["ssim"] < tolerances["min_ssim"]:
        reasons.append(f"ssim {metrics['ssim']:.6f} < {tolerances['min_ssim']:g}")
    return reasons


def compare(args, ffmpeg, ffprobe):
    rendered = FrameSource(args.rendered, ffprobe)
    reference_path = args.golden_dir or args.reference
    # Golden dirs inherit the rendered fps (only used for ffmpeg timestamps;
    # pairing is by frame order either way).
    reference = FrameSource(reference_path, ffprobe, fps_hint=rendered.fps)

    tolerances = {
        "max_mae": args.max_mae,
        "min_psnr": args.min_psnr,
        "pixel_threshold": args.pixel_threshold,
        "max_diff_pct": args.max_diff_pct,
        "min_ssim": args.min_ssim,
    }
    report = {
        "schema_version": SCHEMA_VERSION,
        "rendered": rendered.describe(),
        "reference": reference.describe(),
        "tolerances": tolerances,
        "engine": None,
        "ssim_available": False,
        "frames_compared": 0,
        "rendered_frames": None,
        "reference_frames": None,
        "divergent_frames": [],
        "problems": [],
        "summary": None,
        "frames": [],
        "passed": False,
    }

    if (rendered.width, rendered.height) != (reference.width, reference.height):
        report["problems"].append(
            f"frame size mismatch: rendered {rendered.width}x{rendered.height} "
            f"vs reference {reference.width}x{reference.height}")
        return report

    use_pil = False
    if not args.no_pil:
        try:
            import PIL  # noqa: F401
            use_pil = True
        except ImportError:
            use_pil = False
    report["engine"] = "pillow" if use_pil else "stdlib"

    ssim_values = None
    if not args.no_ssim:
        ssim_values = ssim_per_frame(ffmpeg, rendered, reference)
    report["ssim_available"] = ssim_values is not None
    if ssim_values is None and args.require_ssim:
        raise CompareError(
            "SSIM was required (--require-ssim) but ffmpeg's ssim filter "
            "produced no values for these inputs")

    stream_a = RawFrameStream(ffmpeg, rendered)
    stream_b = RawFrameStream(ffmpeg, reference)
    frames = []
    try:
        while True:
            frame_a = stream_a.read_frame()
            frame_b = stream_b.read_frame()
            if frame_a is None or frame_b is None:
                # Count whatever is left on the longer side, for the report.
                extra_a = 0 if frame_a is None else 1 + stream_a.drain_count()
                extra_b = 0 if frame_b is None else 1 + stream_b.drain_count()
                break
            mae, mse, psnr, diff_pct = frame_metrics(
                frame_a, frame_b, rendered.width, rendered.height,
                args.pixel_threshold, use_pil)
            index = len(frames) + 1
            entry = {
                "index": index,
                "mae": mae,
                "mse": mse,
                "psnr_db": psnr,
                "diff_pct": diff_pct,
                "ssim": ssim_values[index - 1]
                        if ssim_values is not None and index <= len(ssim_values) else None,
                "identical": frame_a == frame_b,
            }
            if reference.kind == "golden_dir" and index <= len(reference.images):
                entry["golden_file"] = reference.images[index - 1].name
            entry["reasons"] = divergence_reasons(entry, tolerances)
            entry["divergent"] = bool(entry["reasons"])
            frames.append(entry)
    finally:
        # Always reap both ffmpeg processes, even on a decode error.  A
        # nonzero ffmpeg exit is never swallowed, however many frames were
        # read: a truncated/corrupt input that happens to yield the same
        # frame count as the reference must not pass as a clean render.
        errors = []
        for stream in (stream_a, stream_b):
            try:
                stream.close()
            except CompareError as exc:
                errors.append(str(exc))
        if errors:
            raise CompareError("; ".join(errors))

    if not frames:
        raise CompareError(
            f"no frames could be compared (rendered={rendered.path}, "
            f"reference={reference.path})")

    rendered_total = len(frames) + extra_a
    reference_total = len(frames) + extra_b
    report["frames"] = frames
    report["frames_compared"] = len(frames)
    report["rendered_frames"] = rendered_total
    report["reference_frames"] = reference_total
    report["divergent_frames"] = [f["index"] for f in frames if f["divergent"]]
    ssim_incomplete = ssim_values is not None and len(ssim_values) != len(frames)
    if ssim_incomplete:
        report["problems"].append(
            f"ssim filter produced {len(ssim_values)} value(s) for "
            f"{len(frames)} compared frame(s); frames without a value were "
            "not checked against --min-ssim")
    if rendered_total != reference_total:
        message = (f"frame count mismatch: rendered has {rendered_total} frame(s), "
                   f"reference has {reference_total}; compared the first {len(frames)}")
        if args.allow_frame_count_mismatch:
            report["problems"].append(message + " (allowed by --allow-frame-count-mismatch)")
        else:
            report["problems"].append(message)

    psnrs = [f["psnr_db"] for f in frames if f["psnr_db"] is not None]
    ssims = [f["ssim"] for f in frames if f["ssim"] is not None]
    report["summary"] = {
        "identical_frames": sum(1 for f in frames if f["identical"]),
        "mean_mae": sum(f["mae"] for f in frames) / len(frames),
        "max_mae": max(f["mae"] for f in frames),
        "worst_mae_frame": max(frames, key=lambda f: f["mae"])["index"],
        "min_psnr_db": min(psnrs) if psnrs else None,
        "max_diff_pct": max(f["diff_pct"] for f in frames),
        "worst_diff_frame": max(frames, key=lambda f: f["diff_pct"])["index"],
        "mean_ssim": sum(ssims) / len(ssims) if ssims else None,
        "min_ssim": min(ssims) if ssims else None,
    }
    count_mismatch = rendered_total != reference_total and not args.allow_frame_count_mismatch
    # An SSIM pass that covered only some frames leaves the rest unchecked
    # against --min-ssim, so it cannot pass either (unless SSIM checking
    # was disabled with --min-ssim=-inf).
    ssim_unchecked = ssim_incomplete and tolerances["min_ssim"] != -math.inf
    report["passed"] = (not report["divergent_frames"] and not count_mismatch
                        and not ssim_unchecked)
    return report


def format_text_report(report, verbose=False):
    lines = []
    rendered, reference = report["rendered"], report["reference"]
    lines.append(f"rendered : {rendered['path']} "
                 f"({rendered['width']}x{rendered['height']}, {rendered['kind']})")
    lines.append(f"reference: {reference['path']} "
                 f"({reference['width']}x{reference['height']}, {reference['kind']})")
    tol = report["tolerances"]
    lines.append(
        "tolerances: mae <= {max_mae:g}, psnr >= {min_psnr:g} dB, "
        "diff_pct <= {max_diff_pct:g}% (pixel threshold {pixel_threshold}), "
        "ssim >= {min_ssim:g}{ssim_note}".format(
            ssim_note="" if report["ssim_available"] else " (ssim unavailable)",
            **tol))
    for problem in report["problems"]:
        lines.append(f"problem: {problem}")
    if report["frames_compared"]:
        summary = report["summary"]
        lines.append(
            f"frames compared: {report['frames_compared']} "
            f"(rendered {report['rendered_frames']}, reference {report['reference_frames']}), "
            f"identical: {summary['identical_frames']}, "
            f"divergent: {len(report['divergent_frames'])}")
        lines.append(
            "mean mae {mean_mae:.4f}, max mae {max_mae:.4f} (frame {worst_mae_frame}), "
            "min psnr {psnr}, max diff {max_diff_pct:.4f}% (frame {worst_diff_frame}), "
            "min ssim {ssim}".format(
                psnr=f"{summary['min_psnr_db']:.2f} dB"
                     if summary["min_psnr_db"] is not None else "inf (all identical)",
                ssim=f"{summary['min_ssim']:.6f}"
                     if summary["min_ssim"] is not None else "n/a",
                **summary))
    shown = report["frames"] if verbose else [f for f in report["frames"] if f["divergent"]]
    if shown:
        lines.append("divergent frames:" if not verbose else "all frames:")
        for frame in shown:
            psnr = "inf" if frame["psnr_db"] is None else f"{frame['psnr_db']:.2f}"
            ssim = "n/a" if frame["ssim"] is None else f"{frame['ssim']:.6f}"
            golden = f" [{frame['golden_file']}]" if "golden_file" in frame else ""
            lines.append(
                f"  frame {frame['index']}{golden}: mae={frame['mae']:.4f} "
                f"psnr={psnr} dB diff={frame['diff_pct']:.4f}% ssim={ssim}"
                + (f"  <- {'; '.join(frame['reasons'])}" if frame["reasons"] else ""))
    lines.append("RESULT: PASS" if report["passed"] else "RESULT: FAIL (divergence)")
    return "\n".join(lines) + "\n"


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------


def build_parser():
    parser = argparse.ArgumentParser(
        description="Compare every frame of a rendered video against golden "
                    "frames or a reference video (MAE/PSNR/diff%/SSIM per frame).",
        epilog="Exit codes: 0 = within tolerance, 1 = divergence, 2 = usage/IO error. "
               "Disable a tolerance with inf/-inf (e.g. --max-mae inf, --min-psnr=-inf).")
    parser.add_argument("rendered", help="rendered video to check (e.g. rendered.mp4); "
                                         "with --write-golden, the known-good reference video")
    parser.add_argument("reference", nargs="?", default=None,
                        help="reference video, or a directory of golden frames "
                             "(auto-detected; see also --golden-dir)")
    parser.add_argument("--golden-dir", default=None,
                        help="directory of golden frame images to compare against")
    parser.add_argument("--write-golden", metavar="DIR", default=None,
                        help="extract golden frames (frame_%%06d.png + golden.json) "
                             "from the rendered/reference video into DIR and exit")
    parser.add_argument("--force", action="store_true",
                        help="with --write-golden, overwrite existing golden frames")
    parser.add_argument("--max-mae", type=float, default=DEFAULT_MAX_MAE,
                        help=f"max mean absolute error per frame (default {DEFAULT_MAX_MAE})")
    parser.add_argument("--min-psnr", type=float, default=DEFAULT_MIN_PSNR,
                        help=f"min PSNR in dB per frame (default {DEFAULT_MIN_PSNR})")
    parser.add_argument("--pixel-threshold", type=int, default=DEFAULT_PIXEL_THRESHOLD,
                        help="a pixel counts as different when a channel differs by "
                             f"more than this, 0-255 (default {DEFAULT_PIXEL_THRESHOLD})")
    parser.add_argument("--max-diff-pct", type=float, default=DEFAULT_MAX_DIFF_PCT,
                        help="max %% of pixels above --pixel-threshold per frame "
                             f"(default {DEFAULT_MAX_DIFF_PCT})")
    parser.add_argument("--min-ssim", type=float, default=DEFAULT_MIN_SSIM,
                        help=f"min SSIM per frame (default {DEFAULT_MIN_SSIM})")
    parser.add_argument("--no-ssim", action="store_true",
                        help="skip the ffmpeg ssim pass (faster; SSIM not checked)")
    parser.add_argument("--require-ssim", action="store_true",
                        help="fail with exit 2 when SSIM cannot be computed, "
                             "instead of silently not checking it")
    parser.add_argument("--allow-frame-count-mismatch", action="store_true",
                        help="compare the common prefix and only warn when the "
                             "frame counts differ")
    parser.add_argument("--json", metavar="PATH", default=None,
                        help="write the full JSON report to PATH ('-' for stdout)")
    parser.add_argument("--report", metavar="PATH", default=None,
                        help="also write the text report to PATH")
    parser.add_argument("--verbose", action="store_true",
                        help="list every frame in the text report, not just divergent ones")
    parser.add_argument("--quiet", action="store_true",
                        help="do not print the text report to stdout")
    parser.add_argument("--no-pil", action="store_true",
                        help="force the stdlib metrics engine even if Pillow is installed")
    parser.add_argument("--ffmpeg", default=None, help="ffmpeg binary (default: $FFMPEG or PATH)")
    parser.add_argument("--ffprobe", default=None, help="ffprobe binary (default: $FFPROBE or PATH)")
    return parser


def validate_args(parser, args):
    if args.write_golden and (args.reference or args.golden_dir):
        parser.error("--write-golden takes only the reference video, no comparison target")
    if not args.write_golden and not (args.reference or args.golden_dir):
        parser.error("give a reference video, a golden directory, --golden-dir, "
                     "or --write-golden DIR")
    if args.reference and args.golden_dir:
        parser.error("give either a positional reference or --golden-dir, not both")
    # NaN tolerances would silently disable every check (all comparisons
    # against NaN are false), so reject them; inf/-inf stay the documented
    # way to disable a single tolerance.
    for flag, value in (("--max-mae", args.max_mae), ("--min-psnr", args.min_psnr),
                        ("--max-diff-pct", args.max_diff_pct),
                        ("--min-ssim", args.min_ssim)):
        if math.isnan(value):
            parser.error(f"{flag} must not be nan (use inf/-inf to disable a tolerance)")
    if not 0 <= args.pixel_threshold <= 255:
        parser.error("--pixel-threshold must be between 0 and 255")
    if args.max_mae < 0 or args.max_diff_pct < 0:
        parser.error("--max-mae and --max-diff-pct must be >= 0 (use inf to disable)")
    if args.min_ssim > 1:
        parser.error("--min-ssim must be <= 1 (use -inf to disable)")
    if args.no_ssim and args.require_ssim:
        parser.error("--no-ssim and --require-ssim are contradictory")


def json_report(report):
    """Strict-JSON rendering of the report.

    Disabled tolerances are inf/-inf in memory; JSON has no such literal
    (Python's default ``Infinity`` output is rejected by strict parsers),
    so they are written as the strings ``"inf"`` / ``"-inf"``.
    """
    safe = dict(report)
    safe["tolerances"] = {
        key: ("inf" if value == math.inf else "-inf" if value == -math.inf else value)
        for key, value in report["tolerances"].items()
    }
    return json.dumps(safe, indent=2, allow_nan=False) + "\n"


def compare_frames(golden_path, candidate_path):
    """Programmatic contract used by selftest.py: compare *candidate_path*
    (a rendered video) against *golden_path* (a reference video or a
    directory of golden frames) with the default tolerances.

    Returns the same report dict as :func:`compare` (``report["passed"]``
    is the verdict).  Note the argument order is golden-first here, the
    opposite of the CLI's ``rendered [reference]`` positionals.  A usage /
    I/O problem (missing file, ffmpeg failure) is reported as a failed
    verdict with the reason in ``problems`` instead of raising, matching
    the self-test's reference logic: missing input is a failure, not a
    crash."""
    args = argparse.Namespace(
        rendered=str(candidate_path),
        reference=str(golden_path),
        golden_dir=None,
        write_golden=None,
        force=False,
        max_mae=DEFAULT_MAX_MAE,
        min_psnr=DEFAULT_MIN_PSNR,
        pixel_threshold=DEFAULT_PIXEL_THRESHOLD,
        max_diff_pct=DEFAULT_MAX_DIFF_PCT,
        min_ssim=DEFAULT_MIN_SSIM,
        no_ssim=False,
        require_ssim=False,
        allow_frame_count_mismatch=False,
        json=None,
        report=None,
        verbose=False,
        quiet=True,
        no_pil=False,
        ffmpeg=None,
        ffprobe=None,
    )
    try:
        return compare(args,
                       find_tool(None, "FFMPEG", "ffmpeg"),
                       find_tool(None, "FFPROBE", "ffprobe"))
    except (CompareError, OSError) as exc:
        return {"schema_version": SCHEMA_VERSION, "passed": False,
                "problems": [str(exc)], "divergent_frames": [],
                "frames_compared": 0}


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    validate_args(parser, args)
    ffmpeg = find_tool(args.ffmpeg, "FFMPEG", "ffmpeg")
    ffprobe = find_tool(args.ffprobe, "FFPROBE", "ffprobe")
    try:
        if args.write_golden:
            return write_golden(ffmpeg, ffprobe, args.rendered, args.write_golden, args.force)
        report = compare(args, ffmpeg, ffprobe)
        text = format_text_report(report, verbose=args.verbose)
        if args.json == "-":
            sys.stdout.write(json_report(report))
        else:
            if args.json:
                Path(args.json).write_text(json_report(report), encoding="utf-8")
            if not args.quiet:
                sys.stdout.write(text)
        if args.report:
            Path(args.report).write_text(text, encoding="utf-8")
    except CompareError as exc:
        print(f"compare_frames: error: {exc}", file=sys.stderr)
        return 2
    except OSError as exc:
        # Unwritable --json/--report/--write-golden paths etc. are I/O
        # errors (exit 2), never a traceback that CI would read as the
        # divergence exit code 1.
        print(f"compare_frames: error: {exc}", file=sys.stderr)
        return 2
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    sys.exit(main())
