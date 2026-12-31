#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Tests for track_object.py. Run with pytest or directly:
    python3 test_track_object.py
The end-to-end test needs ffmpeg + numpy and is skipped without them.
"""

import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import track_object as to  # noqa: E402


def det(frame, x=None, conf=0.9):
    bbox = None if x is None else (float(x), 10.0, 20.0, 20.0)
    return to.Detection(frame, frame / 30.0, bbox, conf)


def test_ncc_finds_template():
    import numpy as np
    rng = np.random.default_rng(42)
    image = rng.normal(100, 5, (80, 120))
    template = rng.normal(150, 40, (16, 20))
    image[30:46, 55:75] = template
    scores = to.ncc_map(image, template)
    y, x = divmod(int(np.argmax(scores)), scores.shape[1])
    assert (x, y) == (55, 30), (x, y)
    assert scores[y, x] > 0.999


def test_fill_gaps_interpolates_short_loss_only():
    dets = [det(0, 0), det(1), det(2), det(3, 30), det(4), det(20), det(21, 60)]
    out = to.fill_gaps(dets, max_gap=12)
    assert out[1].visible and out[1].interpolated
    assert abs(out[1].bbox[0] - 10.0) < 1e-9
    assert abs(out[2].bbox[0] - 20.0) < 1e-9
    assert not out[4].visible and not out[5].visible  # 18-frame gap stays lost


def test_smooth_and_reduce():
    dets = [det(i, i * 10 + (5 if i % 2 else -5)) for i in range(11)]
    smoothed = to.smooth(dets, window=5)
    assert abs(smoothed[5].bbox[0] - 50.0) < 3.0  # jitter mostly removed
    still = [det(i, 100) for i in range(20)]
    kept = to.reduce_keyframes(still, epsilon=2.0, max_interval=0)
    assert [d.frame for d in kept] == [0, 19]  # only run boundaries
    kept = to.reduce_keyframes(still, epsilon=2.0, max_interval=5)
    assert [d.frame for d in kept] == [0, 5, 10, 15, 19]
    moving = [det(i, i * 10) for i in range(6)]
    assert len(to.reduce_keyframes(moving, epsilon=2.0, max_interval=0)) == 6


def test_mlt_rect_and_segments():
    dets = [det(0, 0), det(1, 10), det(2), det(3, 30)]
    assert to.mlt_rect_keyframes(dets) == \
        "0=0 10 20 20 1;1=10 10 20 20 1;2=10 10 20 20 0;3=30 10 20 20 1"
    segs = to.segments(dets)
    assert [(s["visible"], s["start_frame"], s["end_frame"]) for s in segs] == \
        [(True, 0, 1), (False, 2, 2), (True, 3, 3)]


def test_manifest_matches_cli():
    manifest = json.loads(
        (Path(__file__).parent / "manifest.json").read_text(encoding="utf-8"))
    assert manifest["id"] == to.SCRIPT_ID
    assert manifest["version"] == to.SCRIPT_VERSION
    cli = {a.dest for a in to.build_parser()._actions}
    for param in manifest["parameters"]:
        assert param["name"] in cli, param["name"]
        assert param["description"] and "default" in param


def test_end_to_end_template_backend():
    if not shutil.which("ffmpeg"):
        print("skip: ffmpeg not on PATH")
        return
    try:
        import numpy  # noqa: F401
    except ImportError:
        print("skip: numpy not installed")
        return
    with tempfile.TemporaryDirectory() as tmp:
        video = str(Path(tmp) / "synth.mp4")
        # Textured 40x40 box sliding right at 4 px/frame over noise-ish bg.
        subprocess.run(
            ["ffmpeg", "-v", "error", "-f", "lavfi",
             "-i", "color=c=0x303030:s=320x240:r=30:d=1",
             "-f", "lavfi", "-i", "nullsrc=s=40x40:r=30:d=1,"
             "geq=r='random(1)*255':g='random(1)*255':b='random(1)*255',"
             "loop=loop=-1:size=1:start=0",
             "-filter_complex",
             "[0][1]overlay=x='20+4*n':y=100:shortest=1",
             "-c:v", "libx264", "-pix_fmt", "yuv420p", video],
            check=True)
        result = to.run(to.Params(
            input=video, backend="template", bbox=(20, 100, 40, 40),
            analysis_width=0, smoothing=1, epsilon=0.5))
        assert result["schema"] == to.SCHEMA
        assert result["backend"] == "template"
        kfs = [k for k in result["keyframes"] if k["visible"]]
        assert result["stats"]["visible_samples"] >= 25, result["stats"]
        # Box moved right ~4 px/frame: last centre well right of first.
        assert kfs[-1]["bbox_px"][0] > kfs[0]["bbox_px"][0] + 60, kfs[-1]
        assert result["mlt_rect_keyframes"].startswith("0=20 100 40 40 1")


if __name__ == "__main__":
    failures = 0
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            try:
                fn()
                print(f"PASS {name}")
            except Exception as exc:  # noqa: BLE001
                failures += 1
                print(f"FAIL {name}: {exc!r}")
    sys.exit(1 if failures else 0)
