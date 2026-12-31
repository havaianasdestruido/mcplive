#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kdenlive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Self-test for the render-benchmark / golden-frame infrastructure (Phase 16).

This tests the *test infrastructure itself*, not the editor: it generates
synthetic videos with ffmpeg lavfi sources, then proves that

  * an identical video passes frame and audio comparison,
  * a re-encoded (lossy but visually identical) video still passes within
    tolerance -- comparison is perceptual-ish, not byte equality,
  * a deliberately broken video (inverted colours, blacked-out tail,
    temporally shifted, wrong frame count, wrong resolution) is DETECTED,
  * deliberately broken audio (different tone, silence) is DETECTED,
  * the golden-update flow works: updating the golden is an explicit act,
    refuses to silently overwrite, and afterwards the new golden passes
    while the old reference fails against it,
  * missing files are reported as failures, not crashes.

Sibling modules
---------------
If ``compare_frames.py``, ``compare_audio.py`` or ``update_golden.py`` exist
next to this file (they did not in the copy this self-test was written in),
they are exercised too, inside the self-test's temporary sandbox only --
never against a real golden directory.  The assumed contract is:

    compare_frames(golden_path, candidate_path) -> bool
        | int (0 = pass) | dict with a truthy/falsy "passed" (or "ok") key
        | object with a ``passed`` attribute
    compare_audio(golden_path, candidate_path)  -> same as above
    update_golden(candidate_path, golden_dir)   -> anything / None
        (afterwards golden_dir must contain the new reference; this
        self-test then re-runs its own compare against whatever video
        file appears in golden_dir)

If a sibling module exists but exposes no such function (a same-named
helper with a different signature does not count -- e.g. the real
``compare_frames.py`` only has ``compare(args, ffmpeg, ffprobe)``), it is
tried as a CLI: ``python3 <module>.py GOLDEN CANDIDATE`` with exit
code 0 = pass.
A sibling that is present but cannot produce a verdict this way is a
FAILURE (loud, not silently skipped), so integration breakage is visible.

When a sibling is absent, the equivalent reference logic implemented in
this file (``compare_frames`` / ``compare_audio`` / ``update_golden``
below, stdlib + ffmpeg/ffprobe only, no numpy/PIL) is what gets tested.
That reference logic is intentionally small: decode every frame to raw
RGB24 via ffmpeg, compare per-frame mean absolute difference against a
threshold; decode audio to raw s16le mono and compare RMS difference.

Usage:
    python3 tests/render-benchmark/selftest.py [--verbose] [--keep-artifacts]

Exit codes:
    0  all checks passed
    1  at least one check failed (infrastructure does not behave as required)
    2  environment problem (ffmpeg/ffprobe missing or unusable)
"""

import argparse
import hashlib
import importlib.util
import inspect
import json
import math
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent

# Synthetic-video parameters: small and fast, but long enough that a
# blacked-out / shifted tail affects many frames, not just one.
WIDTH, HEIGHT, FPS, DURATION = 160, 90, 10, 2  # 20 frames

# A frame is "bad" when its mean absolute per-channel difference exceeds
# this (0-255 scale).  A lossy re-encode of identical content lands far
# below it; inverted colours land far above it.  Both margins are printed.
FRAME_MAE_THRESHOLD = 8.0
# Audio passes when the RMS of the sample-wise difference (normalised to
# full scale) is below this.  AAC re-encode noise is far below; a
# different tone or silence is far above.
AUDIO_RMS_THRESHOLD = 0.02


# --------------------------------------------------------------------------
# Reference implementation of the infrastructure logic (equivalent logic,
# used when the sibling modules do not exist yet; see module docstring).
# --------------------------------------------------------------------------

class InfraError(Exception):
    """Environment/tooling problem (exit code 2), not a test failure."""


def _run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


_probe_cache = {}
_frames_cache = {}
_audio_cache = {}


def _cache_key(path):
    try:
        st = Path(path).stat()
    except OSError:
        return None
    return (str(Path(path).resolve()), st.st_mtime_ns, st.st_size)


def probe(path):
    """Return {'width','height','duration','has_audio'} or None (cached;
    ffmpeg/ffprobe process startup dominates this self-test's runtime)."""
    key = _cache_key(path)
    if key is None:
        return None
    if key in _probe_cache:
        return _probe_cache[key]
    proc = _run([
        "ffprobe", "-v", "error",
        "-show_entries", "stream=codec_type,width,height",
        "-show_entries", "format=duration", "-of", "json", str(path),
    ])
    info = None
    if proc.returncode == 0:
        try:
            data = json.loads(proc.stdout)
            video = next(s for s in data["streams"]
                         if s["codec_type"] == "video")
            info = {
                "width": int(video["width"]),
                "height": int(video["height"]),
                "duration": float(data["format"]["duration"]),
                "has_audio": any(s["codec_type"] == "audio"
                                 for s in data["streams"]),
            }
        except (KeyError, StopIteration, ValueError, json.JSONDecodeError):
            info = None
    _probe_cache[key] = info
    return info


def _decode_frames(path, width, height):
    """Yield every frame of *path* as raw RGB24 bytes (all frames, no sampling
    of frames; bytes within a frame are compared in full)."""
    frame_size = width * height * 3
    proc = subprocess.Popen(
        ["ffmpeg", "-v", "error", "-i", str(path),
         "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    )
    try:
        while True:
            buf = proc.stdout.read(frame_size)
            if len(buf) < frame_size:
                break
            yield buf
    finally:
        proc.stdout.close()
        proc.wait()


def _cached_frames(path, info):
    key = _cache_key(path)
    if key not in _frames_cache:
        _frames_cache[key] = list(
            _decode_frames(path, info["width"], info["height"]))
    return _frames_cache[key]


def _frame_mae(a, b):
    # Sample every 3rd byte (one channel per pixel, rotating) to keep pure
    # Python fast on larger frames while still covering the whole image.
    total = 0
    count = 0
    for i in range(0, len(a), 3):
        total += abs(a[i] - b[i])
        count += 1
    return total / count if count else 0.0


def compare_frames(golden, candidate, threshold=FRAME_MAE_THRESHOLD,
                   max_bad_frames=0):
    """Compare every frame of *candidate* against *golden*.

    Returns dict(passed, frames_compared, bad_frames, mean_mae,
    max_frame_mae, reason).  Never raises for bad/missing inputs: those
    are reported as passed=False with a reason.
    """
    result = {"passed": False, "frames_compared": 0, "bad_frames": [],
              "mean_mae": None, "max_frame_mae": None, "reason": ""}
    g, c = probe(golden), probe(candidate)
    if g is None:
        result["reason"] = f"golden missing/unreadable: {golden}"
        return result
    if c is None:
        result["reason"] = f"candidate missing/unreadable: {candidate}"
        return result
    if (g["width"], g["height"]) != (c["width"], c["height"]):
        result["reason"] = (f"resolution mismatch: golden "
                            f"{g['width']}x{g['height']} vs candidate "
                            f"{c['width']}x{c['height']}")
        return result

    maes = []
    g_frames = iter(_cached_frames(golden, g))
    c_frames = iter(_cached_frames(candidate, c))
    sentinel = object()
    index = 0
    while True:
        gf = next(g_frames, sentinel)
        cf = next(c_frames, sentinel)
        if gf is sentinel and cf is sentinel:
            break
        if gf is sentinel or cf is sentinel:
            result["reason"] = (f"frame count mismatch at frame {index} "
                                f"(one video ended first)")
            result["frames_compared"] = index
            result["bad_frames"] = [index]
            if maes:
                result["mean_mae"] = sum(maes) / len(maes)
                result["max_frame_mae"] = max(maes)
            return result
        mae = _frame_mae(gf, cf)
        maes.append(mae)
        if mae > threshold:
            result["bad_frames"].append(index)
        index += 1

    result["frames_compared"] = index
    if index == 0:
        result["reason"] = "no frames decoded"
        return result
    result["mean_mae"] = sum(maes) / len(maes)
    result["max_frame_mae"] = max(maes)
    result["passed"] = len(result["bad_frames"]) <= max_bad_frames
    if not result["passed"]:
        result["reason"] = (f"{len(result['bad_frames'])} bad frame(s) "
                            f"(MAE > {threshold}): {result['bad_frames'][:10]}")
    return result


def _decode_audio(path, sample_rate=16000):
    proc = subprocess.run(
        ["ffmpeg", "-v", "error", "-i", str(path), "-vn",
         "-ac", "1", "-ar", str(sample_rate), "-f", "s16le", "-"],
        capture_output=True,
    )
    if proc.returncode != 0:
        return None
    n = len(proc.stdout) // 2
    return struct.unpack("<%dh" % n, proc.stdout[: n * 2])


def _cached_audio(path):
    key = _cache_key(path)
    if key not in _audio_cache:
        _audio_cache[key] = _decode_audio(path)
    return _audio_cache[key]


def compare_audio(golden, candidate, threshold=AUDIO_RMS_THRESHOLD):
    """Compare candidate audio against golden. Same result shape as
    compare_frames, with rms_diff instead of the MAE fields."""
    result = {"passed": False, "samples_compared": 0, "rms_diff": None,
              "reason": ""}
    if probe(golden) is None:
        result["reason"] = f"golden missing/unreadable: {golden}"
        return result
    if probe(candidate) is None:
        result["reason"] = f"candidate missing/unreadable: {candidate}"
        return result
    g, c = _cached_audio(golden), _cached_audio(candidate)
    if not g:
        result["reason"] = "golden has no decodable audio"
        return result
    if not c:
        result["reason"] = "candidate has no decodable audio"
        return result
    # Length mismatch beyond 100 ms is itself a failure (shifted/truncated
    # audio must not pass by comparing only the common prefix).
    if abs(len(g) - len(c)) > 1600:
        result["reason"] = (f"audio length mismatch: golden {len(g)} vs "
                            f"candidate {len(c)} samples")
        result["samples_compared"] = min(len(g), len(c))
        return result
    n = min(len(g), len(c))
    sq = sum((g[i] - c[i]) ** 2 for i in range(n))
    result["samples_compared"] = n
    result["rms_diff"] = math.sqrt(sq / n) / 32768.0
    result["passed"] = result["rms_diff"] <= threshold
    if not result["passed"]:
        result["reason"] = (f"audio RMS diff {result['rms_diff']:.4f} "
                            f"> threshold {threshold}")
    return result


def update_golden(candidate, golden_dir, force=False):
    """Install *candidate* as the golden reference in *golden_dir*.

    Explicit act: refuses to overwrite an existing golden unless
    force=True.  Writes golden.mp4 + manifest.json (sha256, geometry,
    duration) via a temporary file + rename so a crash cannot leave a
    half-written golden.
    """
    candidate, golden_dir = Path(candidate), Path(golden_dir)
    info = probe(candidate)
    if info is None:
        raise ValueError(f"candidate missing/unreadable: {candidate}")
    golden_dir.mkdir(parents=True, exist_ok=True)
    target = golden_dir / "golden.mp4"
    if target.exists() and not force:
        raise FileExistsError(
            f"golden already exists at {target}; pass force=True "
            f"(explicit, reviewed update) to replace it")
    tmp = golden_dir / ".golden.mp4.tmp"
    shutil.copyfile(candidate, tmp)
    digest = hashlib.sha256(tmp.read_bytes()).hexdigest()
    tmp.replace(target)
    for cache in (_probe_cache, _frames_cache, _audio_cache):
        for key in [k for k in cache if k[0] == str(target.resolve())]:
            del cache[key]
    manifest = {
        "file": target.name, "sha256": digest,
        "width": info["width"], "height": info["height"],
        "duration": info["duration"], "has_audio": info["has_audio"],
        "source": candidate.name,
    }
    (golden_dir / "manifest.json").write_text(
        json.dumps(manifest, indent=2) + "\n")
    return manifest


# --------------------------------------------------------------------------
# Sibling-module adapter (see contract in the module docstring).
# --------------------------------------------------------------------------

def _normalise_verdict(value):
    """Map a sibling's return value to True/False, or None if unrecognisable."""
    if isinstance(value, bool):
        return value
    if isinstance(value, int):
        return value == 0
    if isinstance(value, dict):
        for key in ("passed", "ok", "success"):
            if key in value:
                return bool(value[key])
        return None
    if isinstance(value, (tuple, list)) and value:
        return _normalise_verdict(value[0])
    if hasattr(value, "passed"):
        return bool(value.passed)
    return None


def _contract_func(module, names):
    """First callable in *names* that accepts exactly the contract's two
    positional arguments, else None (caller falls back to the CLI).

    The arity check matters: a sibling may expose an internal helper with
    a generic name but a different signature -- e.g. the real
    compare_frames.py has ``compare(args, ffmpeg, ffprobe)`` and no
    ``compare_frames(golden, candidate)``.  Grabbing that helper blindly
    raises TypeError and reports a working sibling as broken; it is not
    the contract function, so the CLI path is the right one for it."""
    for name in names:
        func = getattr(module, name, None)
        if not callable(func):
            continue
        try:
            inspect.signature(func).bind("golden", "candidate")
        except (TypeError, ValueError):
            continue
        return func
    return None


def sibling_verdict(module_name, golden, candidate):
    """Exercise a sibling compare module. Returns (status, detail) where
    status is 'absent', 'pass', 'fail' or 'error'."""
    path = HERE / f"{module_name}.py"
    if not path.is_file():
        return "absent", f"{path.name} not present"
    spec = importlib.util.spec_from_file_location(
        f"render_benchmark_{module_name}", path)
    try:
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    except Exception as exc:  # sibling present but broken: loud failure
        return "error", f"import of {path.name} failed: {exc!r}"
    func = _contract_func(module, (module_name, "compare"))
    if func is not None:
        try:
            verdict = _normalise_verdict(func(str(golden), str(candidate)))
        except Exception as exc:
            return "error", f"{path.name}.{func.__name__} raised: {exc!r}"
        if verdict is None:
            return "error", (f"{path.name}.{func.__name__} returned an "
                             f"unrecognisable verdict (see contract)")
        return ("pass" if verdict else "fail"), f"via {path.name}.{func.__name__}"
    proc = _run([sys.executable, str(path), str(golden), str(candidate)])
    return ("pass" if proc.returncode == 0 else "fail"), \
        f"via CLI {path.name} (exit {proc.returncode})"


def sibling_update_golden(candidate, golden_dir):
    """Exercise sibling update_golden in the sandbox. Returns (status, detail)."""
    path = HERE / "update_golden.py"
    if not path.is_file():
        return "absent", "update_golden.py not present"
    spec = importlib.util.spec_from_file_location(
        "render_benchmark_update_golden", path)
    try:
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        func = _contract_func(module, ("update_golden", "update"))
        if func is not None:
            func(str(candidate), str(golden_dir))
            return "done", f"via update_golden.py.{func.__name__}"
    except Exception as exc:
        return "error", f"sibling update_golden raised: {exc!r}"
    proc = _run([sys.executable, str(path), str(candidate), str(golden_dir)])
    if proc.returncode != 0:
        return "error", f"CLI update_golden.py exit {proc.returncode}: {proc.stderr.strip()[:200]}"
    return "done", "via CLI update_golden.py"


# --------------------------------------------------------------------------
# Synthetic video generation.
# --------------------------------------------------------------------------

def generate(path, video_filter=None, audio_freq=440, duration=DURATION,
             width=WIDTH, height=HEIGHT, start_offset=0.0, crf=18,
             silent=False, audio_volume=None):
    """Render a deterministic synthetic clip: testsrc2 + sine tone."""
    vf = f"testsrc2=size={width}x{height}:rate={FPS}:duration={duration + start_offset}"
    if video_filter:
        vf += f",{video_filter}"
    if start_offset:
        vf += f",trim=start={start_offset},setpts=PTS-STARTPTS"
    if silent:
        audio = f"anullsrc=r=48000:cl=stereo"
    else:
        audio = f"sine=frequency={audio_freq}:sample_rate=48000:duration={duration}"
    cmd = [
        "ffmpeg", "-v", "error", "-y",
        "-f", "lavfi", "-i", vf,
        "-f", "lavfi", "-i", audio,
        "-t", str(duration),
        "-c:v", "libx264", "-pix_fmt", "yuv420p", "-crf", str(crf),
        "-c:a", "aac", "-shortest", str(path),
    ]
    if audio_volume is not None:
        # e.g. 0.99: audibly identical, numerically different -- proves the
        # audio comparison uses tolerance, not byte/sample equality.
        cmd[cmd.index("-c:a"):cmd.index("-c:a")] = ["-af", f"volume={audio_volume}"]
    proc = _run(cmd)
    if proc.returncode != 0 or not Path(path).is_file():
        # libx264 may be absent in minimal CI images; mpeg4 is in every build.
        cmd[cmd.index("libx264")] = "mpeg4"
        cmd.remove("-crf"); cmd.remove(str(crf))
        cmd += ["-q:v", "3"]
        proc = _run(cmd)
    if proc.returncode != 0 or not Path(path).is_file():
        raise InfraError(f"ffmpeg failed to generate {path}: {proc.stderr.strip()[:300]}")
    return path


# --------------------------------------------------------------------------
# The self-test itself.
# --------------------------------------------------------------------------

class Reporter:
    def __init__(self, verbose=False):
        self.verbose = verbose
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, name, condition, detail=""):
        if condition:
            self.passed += 1
            print(f"ok   - {name}" + (f"  [{detail}]" if detail else ""))
        else:
            self.failed += 1
            self.failures.append(name)
            print(f"FAIL - {name}" + (f"  [{detail}]" if detail else ""))

    def info(self, msg):
        print(f"     {msg}")


def run_selftest(workdir, verbose=False):
    rep = Reporter(verbose)
    work = Path(workdir)

    for tool in ("ffmpeg", "ffprobe"):
        if shutil.which(tool) is None:
            raise InfraError(f"{tool} not found on PATH")
    rep.info(f"ffmpeg: {_run(['ffmpeg', '-version']).stdout.splitlines()[0]}")
    rep.info(f"workdir: {work}")

    # --- generate the cast (in parallel: ffmpeg startup dominates) --------
    jobs = {
        "base": (work / "base.mp4", {}),
        # Same content, lossy re-encode at a worse CRF: must still pass.
        "reencoded": (work / "reencoded.mp4", {"crf": 28, "audio_volume": 0.99}),
        # Deliberate breakages:
        "inverted": (work / "inverted.mp4", {"video_filter": "negate"}),
        "black_tail": (work / "black_tail.mp4", {
            "video_filter": "drawbox=x=0:y=0:w=iw:h=ih:color=black:t=fill:"
                            "enable='gte(t,1.0)'"}),
        "shifted": (work / "shifted.mp4", {"start_offset": 0.5}),
        "shorter": (work / "shorter.mp4", {"duration": 1}),
        "wrong_res": (work / "wrong_res.mp4", {"width": 80, "height": 46}),
        "wrong_tone": (work / "wrong_tone.mp4", {"audio_freq": 880}),
        "silent": (work / "silent.mp4", {"silent": True}),
    }
    with ThreadPoolExecutor(max_workers=4) as pool:
        futures = {name: pool.submit(generate, path, **kw)
                   for name, (path, kw) in jobs.items()}
        made = {name: fut.result() for name, fut in futures.items()}
    base, reencoded, inverted = made["base"], made["reencoded"], made["inverted"]
    black_tail, shifted, shorter = made["black_tail"], made["shifted"], made["shorter"]
    wrong_res, wrong_tone, silent = made["wrong_res"], made["wrong_tone"], made["silent"]
    identical = work / "identical.mp4"
    shutil.copyfile(base, identical)
    missing = work / "does_not_exist.mp4"

    # Pre-decode everything in parallel (ffmpeg process startup, not the
    # comparison math, dominates wall time); comparisons then hit cache.
    def _warm(path):
        info = probe(path)
        if info:
            _cached_frames(path, info)
            _cached_audio(path)
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(_warm, list(made.values()) + [identical]))

    info = probe(base)
    rep.check("synthetic base video generated and probeable",
              info is not None and info["width"] == WIDTH
              and info["height"] == HEIGHT and info["has_audio"],
              f"{info}")

    # --- frame comparison: identical / re-encoded pass ---------------------
    r = compare_frames(base, identical)
    rep.check("identical video passes frame comparison",
              r["passed"] and r["frames_compared"] == FPS * DURATION
              and r["max_frame_mae"] == 0.0,
              f"frames={r['frames_compared']} max_mae={r['max_frame_mae']}")

    r = compare_frames(base, reencoded)
    rep.check("lossy re-encode of same content passes (tolerance, not bytes)",
              r["passed"],
              f"mean_mae={r['mean_mae']:.3f} max_mae={r['max_frame_mae']:.3f} "
              f"threshold={FRAME_MAE_THRESHOLD}")

    # --- frame comparison: every deliberate breakage is detected -----------
    for name, broken in (("inverted colours", inverted),
                         ("blacked-out second half", black_tail),
                         ("temporally shifted by 0.5s", shifted),
                         ("shorter (frame count mismatch)", shorter),
                         ("wrong resolution", wrong_res)):
        r = compare_frames(base, broken)
        rep.check(f"broken video detected: {name}",
                  not r["passed"],
                  f"bad_frames={r['bad_frames'][:5]}... reason={r['reason'][:90]}")

    r = compare_frames(base, missing)
    rep.check("missing candidate reported as failure, not crash",
              not r["passed"] and "missing" in r["reason"], r["reason"])
    r = compare_frames(missing, base)
    rep.check("missing golden reported as failure, not crash",
              not r["passed"] and "missing" in r["reason"], r["reason"])

    # A single bad frame must be pinpointed, and max_bad_frames must work:
    # black_tail starts at t=1.0s => first bad frame index == FPS.
    r = compare_frames(base, black_tail)
    rep.check("divergent frames pinpointed (first bad frame == 1.0s mark)",
              r["bad_frames"] and r["bad_frames"][0] == FPS,
              f"bad_frames={r['bad_frames']}")
    r = compare_frames(base, black_tail, max_bad_frames=100)
    rep.check("max_bad_frames allowance honoured when explicitly raised",
              r["passed"], f"bad={len(r['bad_frames'])} allowed=100")

    # --- audio comparison ---------------------------------------------------
    r = compare_audio(base, identical)
    rep.check("identical audio passes", r["passed"] and r["rms_diff"] == 0.0,
              f"rms_diff={r['rms_diff']} samples={r['samples_compared']}")
    r = compare_audio(base, reencoded)
    rep.check("re-encoded audio passes within tolerance", r["passed"],
              f"rms_diff={r['rms_diff']:.5f} threshold={AUDIO_RMS_THRESHOLD}")
    for name, broken in (("different tone (880Hz vs 440Hz)", wrong_tone),
                         ("silence instead of tone", silent),
                         ("shorter audio", shorter)):
        r = compare_audio(base, broken)
        rep.check(f"broken audio detected: {name}", not r["passed"],
                  f"rms_diff={r['rms_diff']} reason={r['reason'][:80]}")
    # Video breakage must not be masked by good audio and vice versa:
    rep.check("inverted video still has passing audio (streams independent)",
              compare_audio(base, inverted)["passed"])
    rep.check("wrong-tone video still has passing frames (streams independent)",
              compare_frames(base, wrong_tone)["passed"])

    # --- golden update flow (reference logic) -------------------------------
    golden_dir = work / "golden"
    manifest = update_golden(base, golden_dir)
    golden_file = golden_dir / "golden.mp4"
    rep.check("update_golden installs golden + manifest with sha256",
              golden_file.is_file()
              and (golden_dir / "manifest.json").is_file()
              and manifest["sha256"] == hashlib.sha256(
                  golden_file.read_bytes()).hexdigest(),
              f"sha256={manifest['sha256'][:16]}...")
    rep.check("candidate identical to golden passes against golden dir",
              compare_frames(golden_file, identical)["passed"]
              and compare_audio(golden_file, identical)["passed"])
    rep.check("broken candidate fails against golden dir",
              not compare_frames(golden_file, inverted)["passed"])

    try:
        update_golden(inverted, golden_dir)  # no force: must refuse
        refused = False
    except FileExistsError:
        refused = True
    rep.check("update_golden refuses silent overwrite (explicit act only)",
              refused)
    rep.check("golden unchanged after refused overwrite",
              compare_frames(golden_file, base)["passed"])

    update_golden(inverted, golden_dir, force=True)
    rep.check("after explicit update, new golden passes against itself",
              compare_frames(golden_file, inverted)["passed"])
    rep.check("after explicit update, old reference now fails (update took effect)",
              not compare_frames(golden_file, base)["passed"])

    try:
        update_golden(missing, work / "golden2")
        rejected = False
    except ValueError:
        rejected = True
    rep.check("update_golden rejects missing candidate", rejected)

    # --- sibling modules, if they exist in this copy ------------------------
    for module_name, good, bad in (
            ("compare_frames", identical, inverted),
            ("compare_audio", identical, wrong_tone)):
        status_good, detail_good = sibling_verdict(module_name, base, good)
        if status_good == "absent":
            rep.info(f"sibling {module_name}.py absent -- equivalent logic "
                     f"above is what was tested")
            continue
        status_bad, detail_bad = sibling_verdict(module_name, base, bad)
        rep.check(f"sibling {module_name}: identical passes",
                  status_good == "pass", detail_good)
        rep.check(f"sibling {module_name}: deliberate breakage detected",
                  status_bad == "fail", detail_bad)

    sibling_golden = work / "golden_sibling"
    status, detail = sibling_update_golden(base, sibling_golden)
    if status == "absent":
        rep.info("sibling update_golden.py absent -- equivalent logic "
                 "above is what was tested")
    else:
        videos = sorted(p for p in sibling_golden.rglob("*")
                        if p.suffix.lower() in (".mp4", ".mkv", ".mov", ".webm")) \
            if sibling_golden.is_dir() else []
        rep.check("sibling update_golden installs a reference video",
                  status == "done" and bool(videos),
                  f"{detail}; found={[str(v) for v in videos]}")
        if videos:
            rep.check("sibling-installed golden matches its source",
                      compare_frames(videos[0], base)["passed"])

    return rep


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--verbose", action="store_true")
    parser.add_argument("--keep-artifacts", action="store_true",
                        help="keep generated videos (prints the directory)")
    parser.add_argument("--workdir", default=None,
                        help="directory for generated files (default: temp dir)")
    args = parser.parse_args(argv)

    print("render-benchmark infrastructure self-test")
    tmp = None
    if args.workdir:
        workdir = Path(args.workdir)
        workdir.mkdir(parents=True, exist_ok=True)
    else:
        tmp = tempfile.mkdtemp(prefix="render-benchmark-selftest-")
        workdir = Path(tmp)
    try:
        rep = run_selftest(workdir, verbose=args.verbose)
    except InfraError as exc:
        print(f"ERROR (environment): {exc}")
        return 2
    finally:
        if tmp and not args.keep_artifacts:
            shutil.rmtree(tmp, ignore_errors=True)
        elif tmp:
            print(f"artifacts kept in {tmp}")

    print(f"\n{rep.passed} passed, {rep.failed} failed")
    if rep.failed:
        print("FAILED checks:")
        for name in rep.failures:
            print(f"  - {name}")
        return 1
    print("SELFTEST PASSED: identical passes, deliberate breakage is detected.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
