#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""evidence_report.py -- HTML evidence report for render-regression CI (Phase 16).

Reads the JSON produced by ``compare_frames`` (golden-frame comparison of the
5 s render-benchmark video) and writes a single self-contained HTML page that
a reviewer can open from a CI artifact to see *why* a PR broke rendering:
every divergent frame side by side (golden vs. actual vs. diff), its metrics,
the thresholds that were applied, and the overall verdict.

Standard library only; no network, no JavaScript dependency (the small inline
script only powers the status filter -- the page is fully readable without it).

Canonical input schema (what compare_frames should emit)::

    {
      "schema_version": 1,
      "verdict": "fail",                  // "pass" | "fail" (optional, derived)
      "generated_at": "2026-12-29T23:45:00Z",
      "metadata": {                       // free-form, rendered as a table
        "commit": "abc1234", "branch": "pr-42", "pr": 42,
        "project": "render-benchmark.kdenlive", "fps": 30,
        "width": 1280, "height": 720
      },
      "thresholds": {                     // free-form, rendered as a table
        "ssim_min": 0.99, "psnr_min_db": 40.0,
        "mae_max": 1.0, "changed_pixel_ratio_max": 0.001
      },
      "summary": {                        // optional; recomputed from frames
        "total_frames": 150, "passed_frames": 147,
        "divergent_frames": 3, "missing_frames": 0
      },
      "frames": [
        {
          "index": 42,
          "timestamp_s": 1.4,
          "status": "divergent",          // "pass" | "divergent" | "missing"
          "golden": "golden/frame_0042.png",
          "actual": "actual/frame_0042.png",
          "diff":   "diff/frame_0042.png",
          "metrics": {
            "mae": 12.3, "rmse": 20.1, "psnr_db": 22.4, "ssim": 0.81,
            "max_delta": 255, "changed_pixel_ratio": 0.37
          }
        }
      ]
    }

The parser is deliberately tolerant of alias field names (``reference`` for
``golden``, ``current``/``rendered`` for ``actual``, ``frame`` for ``index``,
metrics flattened onto the frame object, a bare top-level list of frames,
...) so the report keeps working while compare_frames' schema settles.  Image
paths are resolved relative to the JSON file first, then ``--base-dir``, then
the current directory.  By default images are embedded as base64 data URIs so
the HTML can be uploaded as a lone CI artifact; ``--no-embed`` links to the
files instead (paths relative to the HTML output).

Exit status: 0 when the report was written -- even for a failing verdict,
because failing the PR is compare_frames'/CI's job and a report step must not
mask it.  Pass ``--exit-code-on-fail`` to get exit 1 on a fail verdict.
Exit 2 means the input could not be read/parsed.
"""

from __future__ import annotations

import argparse
import base64
import html
import json
import math
import os
import sys
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Iterable, Optional

# --------------------------------------------------------------------------
# Field aliases (canonical name first)
# --------------------------------------------------------------------------

FRAMES_KEYS = ("frames", "results", "comparisons", "items", "per_frame")
INDEX_KEYS = ("index", "frame_index", "frame", "frame_number", "number", "id")
TIME_KEYS = ("timestamp_s", "timestamp", "time_s", "time", "pts_s", "pts")
TIMECODE_KEYS = ("timecode", "tc")
STATUS_KEYS = ("status", "result", "verdict", "outcome")
GOLDEN_KEYS = ("golden", "reference", "expected", "golden_path", "reference_path")
ACTUAL_KEYS = ("actual", "current", "rendered", "output", "actual_path", "rendered_path")
DIFF_KEYS = ("diff", "diff_image", "difference", "diff_path")
METRICS_KEYS = ("metrics", "metric", "scores", "stats")
THRESHOLD_KEYS = ("thresholds", "threshold", "tolerances", "tolerance", "limits")
METADATA_KEYS = ("metadata", "meta", "context", "run", "environment")
SUMMARY_KEYS = ("summary", "totals", "aggregate", "aggregates")

# metric key -> (label, format spec, "higher is better" or None)
KNOWN_METRICS: dict[str, tuple[str, str, Optional[bool]]] = {
    "ssim": ("SSIM", "{:.4f}", True),
    "psnr_db": ("PSNR (dB)", "{:.2f}", True),
    "psnr": ("PSNR (dB)", "{:.2f}", True),
    "mae": ("MAE", "{:.3f}", False),
    "mean_absolute_error": ("MAE", "{:.3f}", False),
    "rmse": ("RMSE", "{:.3f}", False),
    "mse": ("MSE", "{:.3f}", False),
    "max_delta": ("Max delta", "{:.0f}", False),
    "mean_delta": ("Mean delta", "{:.3f}", False),
    "changed_pixel_ratio": ("Changed pixels", "{:.2%}", False),
    "changed_pixels_ratio": ("Changed pixels", "{:.2%}", False),
    "pct_pixels_changed": ("Changed pixels", "{:.2f}%", False),
    "percent_pixels_changed": ("Changed pixels", "{:.2f}%", False),
    "changed_pixels": ("Changed pixels (n)", "{:.0f}", False),
    "perceptual_hash_distance": ("pHash distance", "{:.0f}", False),
    "hash_distance": ("Hash distance", "{:.0f}", False),
}

DIVERGENT_WORDS = {"divergent", "fail", "failed", "failure", "mismatch",
                   "different", "changed", "error", "regression"}
PASS_WORDS = {"pass", "passed", "ok", "match", "matched", "identical",
              "same", "success", "within_tolerance"}
MISSING_WORDS = {"missing", "absent", "not_found", "skipped", "skip"}

IMAGE_MIME = {
    ".png": "image/png", ".jpg": "image/jpeg", ".jpeg": "image/jpeg",
    ".webp": "image/webp", ".gif": "image/gif", ".bmp": "image/bmp",
    ".avif": "image/avif",
}
_MAGIC = ((b"\x89PNG\r\n\x1a\n", "image/png"), (b"\xff\xd8\xff", "image/jpeg"),
          (b"GIF8", "image/gif"), (b"BM", "image/bmp"))


# --------------------------------------------------------------------------
# Model
# --------------------------------------------------------------------------

@dataclass
class Frame:
    index: Optional[int]
    timestamp_s: Optional[float]
    timecode: Optional[str]
    status: str  # "pass" | "divergent" | "missing" | "unknown"
    golden: Optional[str]
    actual: Optional[str]
    diff: Optional[str]
    metrics: dict[str, float] = field(default_factory=dict)
    note: Optional[str] = None

    @property
    def label(self) -> str:
        bits = []
        if self.index is not None:
            bits.append(f"frame {self.index}")
        if self.timecode:
            bits.append(self.timecode)
        elif self.timestamp_s is not None:
            bits.append(f"{self.timestamp_s:.3f}s")
        return " · ".join(bits) or "frame ?"

    def severity(self) -> tuple[float, float, float]:
        """Sort key: most divergent first (changed ratio, MAE, low SSIM)."""
        m = self.metrics
        changed = m.get("changed_pixel_ratio", m.get("changed_pixels_ratio", 0.0))
        if "pct_pixels_changed" in m:
            changed = max(changed, m["pct_pixels_changed"] / 100.0)
        mae = m.get("mae", m.get("mean_absolute_error", m.get("rmse", 0.0)))
        ssim = m.get("ssim", 1.0)
        return (-changed, -mae, ssim)


@dataclass
class Report:
    verdict: str  # "pass" | "fail" | "inconclusive"
    frames: list[Frame]
    thresholds: dict[str, Any]
    metadata: dict[str, Any]
    declared_summary: dict[str, Any]
    generated_at: str
    source_name: str

    def counts(self) -> dict[str, int]:
        c = {"total": len(self.frames), "pass": 0, "divergent": 0,
             "missing": 0, "unknown": 0}
        for f in self.frames:
            c[f.status if f.status in c else "unknown"] += 1
        return c


# --------------------------------------------------------------------------
# Parsing (tolerant)
# --------------------------------------------------------------------------

def _first(d: dict, keys: Iterable[str]) -> Any:
    for k in keys:
        if k in d and d[k] not in (None, ""):
            return d[k]
    return None


def _as_float(v: Any) -> Optional[float]:
    if isinstance(v, bool):
        return None
    if isinstance(v, (int, float)):
        return float(v) if math.isfinite(float(v)) else None
    if isinstance(v, str):
        try:
            f = float(v.strip().rstrip("%"))
        except ValueError:
            return None
        return f if math.isfinite(f) else None
    return None


def _as_int(v: Any) -> Optional[int]:
    f = _as_float(v)
    return int(f) if f is not None else None


def _status_of(raw: dict) -> str:
    word = _first(raw, STATUS_KEYS)
    if isinstance(word, str):
        w = word.strip().lower().replace(" ", "_").replace("-", "_")
        if w in DIVERGENT_WORDS:
            return "divergent"
        if w in PASS_WORDS:
            return "pass"
        if w in MISSING_WORDS:
            return "missing"
    for key, val in (("divergent", True), ("passed", False), ("pass", False),
                     ("match", False), ("matches", False), ("ok", False)):
        if isinstance(raw.get(key), bool):
            return "divergent" if raw[key] is val else "pass"
    if raw.get("missing") is True:
        return "missing"
    return "unknown"


def _metrics_of(raw: dict) -> dict[str, float]:
    out: dict[str, float] = {}
    nested = _first(raw, METRICS_KEYS)
    sources = [nested] if isinstance(nested, dict) else []
    sources.append(raw)  # flattened metrics on the frame itself
    for src in sources:
        for key, val in src.items():
            if key in out:
                continue
            f = _as_float(val)
            if f is not None and (src is not raw or key in KNOWN_METRICS):
                out[str(key)] = f
    return out


def _frame_of(raw: Any, position: int) -> Optional[Frame]:
    if not isinstance(raw, dict):
        return None
    note = _first(raw, ("note", "message", "error", "reason", "detail"))
    return Frame(
        index=_as_int(_first(raw, INDEX_KEYS)),
        timestamp_s=_as_float(_first(raw, TIME_KEYS)),
        timecode=(str(_first(raw, TIMECODE_KEYS))
                  if _first(raw, TIMECODE_KEYS) is not None else None),
        status=_status_of(raw),
        golden=_path_str(_first(raw, GOLDEN_KEYS)),
        actual=_path_str(_first(raw, ACTUAL_KEYS)),
        diff=_path_str(_first(raw, DIFF_KEYS)),
        metrics=_metrics_of(raw),
        note=str(note) if note is not None else None,
    )


def _path_str(v: Any) -> Optional[str]:
    if isinstance(v, str) and v.strip():
        return v.strip()
    if isinstance(v, dict):  # e.g. {"path": "...", "sha256": "..."}
        inner = _first(v, ("path", "file", "filename", "url"))
        return _path_str(inner)
    return None


def parse_report(data: Any, source_name: str, generated_at: Optional[str]) -> Report:
    if isinstance(data, list):
        data = {"frames": data}
    if not isinstance(data, dict):
        raise ValueError("top-level JSON must be an object or a list of frames")

    raw_frames = _first(data, FRAMES_KEYS)
    if raw_frames is None:
        raise ValueError(
            "no frame list found (looked for: " + ", ".join(FRAMES_KEYS) + ")")
    if not isinstance(raw_frames, list):
        raise ValueError("frame list is not a JSON array")
    frames = [f for i, r in enumerate(raw_frames)
              if (f := _frame_of(r, i)) is not None]

    def _dict_of(keys: Iterable[str]) -> dict[str, Any]:
        v = _first(data, keys)
        return dict(v) if isinstance(v, dict) else {}

    metadata = _dict_of(METADATA_KEYS)
    # Promote well-known top-level provenance fields into metadata.
    for key in ("commit", "branch", "pr", "pull_request", "project", "fps",
                "width", "height", "duration_s", "renderer", "version",
                "run_url", "job_url"):
        if key in data and key not in metadata:
            metadata[key] = data[key]

    verdict = _verdict_of(data, frames)
    gen = generated_at or _first(data, ("generated_at", "timestamp", "date"))
    if not isinstance(gen, str) or not gen.strip():
        gen = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    return Report(verdict=verdict, frames=frames,
                  thresholds=_dict_of(THRESHOLD_KEYS), metadata=metadata,
                  declared_summary=_dict_of(SUMMARY_KEYS),
                  generated_at=gen.strip(), source_name=source_name)


def _verdict_of(data: dict, frames: list[Frame]) -> str:
    word = _first(data, ("verdict", "status", "result", "outcome"))
    if isinstance(word, str):
        w = word.strip().lower()
        if w in DIVERGENT_WORDS:
            return "fail"
        if w in PASS_WORDS:
            return "pass"
    for key in ("passed", "pass", "ok", "success"):
        if isinstance(data.get(key), bool):
            return "pass" if data[key] else "fail"
    if any(f.status in ("divergent", "missing") for f in frames):
        return "fail"
    if frames and all(f.status == "pass" for f in frames):
        return "pass"
    return "inconclusive"


# --------------------------------------------------------------------------
# Image resolution / embedding
# --------------------------------------------------------------------------

class ImageResolver:
    def __init__(self, json_dir: Path, base_dir: Optional[Path],
                 output_dir: Path, embed: bool, max_embed_bytes: int):
        self.search = [d for d in (json_dir, base_dir, Path.cwd()) if d]
        self.output_dir = output_dir
        self.embed = embed
        self.max_embed_bytes = max_embed_bytes
        self._cache: dict[str, tuple[Optional[str], Optional[str]]] = {}

    def resolve(self, raw: Optional[str]) -> Optional[Path]:
        if not raw or raw.startswith(("http://", "https://", "data:")):
            return None
        p = Path(raw).expanduser()
        if p.is_absolute():
            return p if p.is_file() else None
        for root in self.search:
            cand = root / p
            if cand.is_file():
                return cand
        return None

    def src(self, raw: Optional[str]) -> tuple[Optional[str], Optional[str]]:
        """Return (img src, problem) -- exactly one of them is set."""
        if not raw:
            return None, "not provided"
        if raw in self._cache:
            return self._cache[raw]
        result = self._src(raw)
        self._cache[raw] = result
        return result

    def _src(self, raw: str) -> tuple[Optional[str], Optional[str]]:
        if raw.startswith(("http://", "https://", "data:")):
            return raw, None
        path = self.resolve(raw)
        if path is None:
            return None, "file not found"
        if not self.embed:
            try:
                return os.path.relpath(path, self.output_dir), None
            except ValueError:  # different drive on Windows
                return str(path), None
        size = path.stat().st_size
        if size > self.max_embed_bytes:
            return None, (f"too large to embed ({size / 1e6:.1f} MB > "
                          f"{self.max_embed_bytes / 1e6:.1f} MB cap)")
        data = path.read_bytes()
        mime = IMAGE_MIME.get(path.suffix.lower())
        if mime is None:
            mime = next((m for magic, m in _MAGIC if data.startswith(magic)),
                        "application/octet-stream")
        return f"data:{mime};base64," + base64.b64encode(data).decode(), None


# --------------------------------------------------------------------------
# HTML rendering
# --------------------------------------------------------------------------

CSS = """
:root{color-scheme:light dark;--bg:#fff;--fg:#1a1a1a;--muted:#666;--card:#f6f6f6;
--border:#ddd;--fail:#b00020;--pass:#137333;--warn:#b06000;--chip:#ececec}
@media(prefers-color-scheme:dark){:root{--bg:#161616;--fg:#eee;--muted:#aaa;
--card:#202020;--border:#383838;--fail:#ff6b6b;--pass:#5fd08a;--warn:#ffb74d;
--chip:#2c2c2c}}
*{box-sizing:border-box}body{margin:0 auto;max-width:1200px;padding:24px 16px 64px;
font:15px/1.5 system-ui,-apple-system,"Segoe UI",sans-serif;background:var(--bg);color:var(--fg)}
h1{font-size:24px;margin:0 0 4px}h2{font-size:18px;margin:32px 0 10px}
.sub{color:var(--muted);margin:0 0 16px;word-break:break-all}
.verdict{border:2px solid;border-radius:10px;padding:14px 18px;font-size:18px;font-weight:700}
.verdict.fail{border-color:var(--fail);color:var(--fail)}
.verdict.pass{border-color:var(--pass);color:var(--pass)}
.verdict.inconclusive{border-color:var(--warn);color:var(--warn)}
.verdict small{display:block;font-size:14px;font-weight:400;color:var(--fg);margin-top:4px}
table{border-collapse:collapse;margin:8px 0}th,td{border:1px solid var(--border);
padding:5px 10px;text-align:left;vertical-align:top}th{background:var(--card)}
.counts{display:flex;flex-wrap:wrap;gap:10px;margin:16px 0}
.counts div{background:var(--card);border:1px solid var(--border);border-radius:8px;
padding:8px 16px;text-align:center}.counts b{display:block;font-size:22px}
.filters button{font:inherit;padding:4px 14px;margin-right:8px;border-radius:999px;
border:1px solid var(--border);background:var(--card);color:var(--fg);cursor:pointer}
.filters button[aria-pressed=true]{outline:2px solid currentColor}
.frame{border:1px solid var(--border);border-radius:10px;padding:14px;margin:16px 0;background:var(--card)}
.frame h3{margin:0 0 8px;font-size:16px}
.badge{display:inline-block;padding:1px 10px;border-radius:999px;font-size:12px;
font-weight:700;vertical-align:2px;margin-left:8px;border:1px solid}
.badge.divergent{color:var(--fail)}.badge.pass{color:var(--pass)}
.badge.missing,.badge.unknown{color:var(--warn)}
.shots{display:grid;grid-template-columns:repeat(3,1fr);gap:12px}
@media(max-width:760px){.shots{grid-template-columns:1fr}}
figure{margin:0}figcaption{font-weight:600;margin-bottom:4px}
figure img{width:100%;height:auto;display:block;border:1px solid var(--border);
border-radius:6px;background:repeating-conic-gradient(#8883 0 25%,transparent 0 50%) 0 0/16px 16px}
.path{color:var(--muted);font-size:12px;word-break:break-all;margin-top:3px}
.placeholder{border:1px dashed var(--border);border-radius:6px;padding:32px 8px;
text-align:center;color:var(--muted)}
.chips{margin-top:10px}.chip{display:inline-block;background:var(--chip);
border-radius:999px;padding:2px 11px;margin:0 6px 6px 0;font-size:13px}
.note{color:var(--warn);margin:8px 0 0}code{font-family:ui-monospace,monospace;font-size:13px}
footer{color:var(--muted);font-size:13px;margin-top:40px}
"""

JS = """
document.querySelectorAll('.filters button').forEach(function(b){
 b.addEventListener('click',function(){
  document.querySelectorAll('.filters button').forEach(function(x){
   x.setAttribute('aria-pressed',x===b?'true':'false')});
  var f=b.dataset.filter;
  document.querySelectorAll('.frame').forEach(function(c){
   c.style.display=(f==='all'||c.dataset.status===f)?'':'none'})})});
"""

VERDICT_TEXT = {
    "fail": ("✗ RENDER REGRESSION — frames diverge from the golden reference",
             "This PR changes the rendered output. Inspect the divergent "
             "frames below; if the change is intended, updating the golden "
             "frames must be an explicit, reviewed act."),
    "pass": ("✓ PASS — every frame matches the golden reference",
             "No frame diverged beyond the configured tolerance."),
    "inconclusive": ("? INCONCLUSIVE — no usable per-frame verdict",
                     "The comparison JSON carried neither an explicit verdict "
                     "nor per-frame statuses that settle the result."),
}


def esc(v: Any) -> str:
    return html.escape(str(v), quote=True)


def fmt_metric(key: str, value: float) -> str:
    label, spec, _ = KNOWN_METRICS.get(key, (key, "{:.4g}", None))
    try:
        return f"{label}: {spec.format(value)}"
    except (ValueError, OverflowError):
        return f"{label}: {value}"


def _kv_table(title: str, mapping: dict[str, Any]) -> str:
    if not mapping:
        return ""
    rows = "".join(
        f"<tr><th>{esc(k)}</th><td>{esc(_scalar(v))}</td></tr>"
        for k, v in mapping.items())
    return f"<h2>{esc(title)}</h2><table>{rows}</table>"


def _scalar(v: Any) -> str:
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, float):
        return f"{v:.6g}"
    if isinstance(v, (dict, list)):
        return json.dumps(v, ensure_ascii=False)
    return str(v)


def _aggregate_rows(frames: list[Frame]) -> str:
    keys: list[str] = []
    for f in frames:
        for k in f.metrics:
            if k in KNOWN_METRICS and k not in keys:
                keys.append(k)
    if not keys or not frames:
        return ""
    rows = []
    for k in keys:
        vals = [(f.metrics[k], f) for f in frames if k in f.metrics]
        label, spec, higher_better = KNOWN_METRICS[k]
        worst = (min if higher_better else max)(vals, key=lambda t: t[0])
        mean = sum(v for v, _ in vals) / len(vals)
        rows.append(
            f"<tr><th>{esc(label)}</th><td>{esc(spec.format(mean))}</td>"
            f"<td>{esc(spec.format(worst[0]))} ({esc(worst[1].label)})</td>"
            f"<td>{len(vals)}</td></tr>")
    return ("<h2>Metric aggregates (all frames)</h2><table>"
            "<tr><th>Metric</th><th>Mean</th><th>Worst</th><th>Frames</th></tr>"
            + "".join(rows) + "</table>")


def _shot(caption: str, raw: Optional[str], resolver: ImageResolver,
          alt: str) -> str:
    src, problem = resolver.src(raw)
    if src is not None:
        img = f'<img src="{esc(src)}" alt="{esc(alt)}" loading="lazy">'
        # Don't wrap embedded images in a link: it would duplicate the
        # whole base64 payload in the href and double the artifact size.
        body = img if src.startswith("data:") else (
            f'<a href="{esc(src)}" target="_blank" rel="noopener">{img}</a>')
    else:
        body = f'<div class="placeholder">{esc(problem or "unavailable")}</div>'
    path = f'<div class="path">{esc(raw)}</div>' if raw else ""
    return (f"<figure><figcaption>{esc(caption)}</figcaption>"
            f"{body}{path}</figure>")


def _frame_card(frame: Frame, resolver: ImageResolver) -> str:
    chips = "".join(f'<span class="chip">{esc(fmt_metric(k, v))}</span>'
                    for k, v in frame.metrics.items())
    note = f'<p class="note">{esc(frame.note)}</p>' if frame.note else ""
    return (
        f'<section class="frame" data-status="{esc(frame.status)}">'
        f"<h3>{esc(frame.label)}"
        f'<span class="badge {esc(frame.status)}">{esc(frame.status)}</span></h3>'
        f'<div class="shots">'
        f"{_shot('Golden (reference)', frame.golden, resolver, frame.label + ' golden')}"
        f"{_shot('Actual (this PR)', frame.actual, resolver, frame.label + ' actual')}"
        f"{_shot('Diff', frame.diff, resolver, frame.label + ' diff')}"
        f"</div>"
        + (f'<div class="chips">{chips}</div>' if chips else "")
        + note + "</section>")


def render_html(report: Report, resolver: ImageResolver, title: str,
                max_frames: int) -> str:
    counts = report.counts()
    headline, explanation = VERDICT_TEXT[report.verdict]
    divergent = sorted((f for f in report.frames
                        if f.status in ("divergent", "missing", "unknown")),
                       key=Frame.severity)
    passing = [f for f in report.frames if f.status == "pass"]
    shown = divergent if max_frames <= 0 else divergent[:max_frames]
    truncated = len(divergent) - len(shown)

    count_boxes = "".join(
        f"<div><b>{counts[k]}</b>{label}</div>"
        for k, label in (("total", "frames compared"), ("pass", "pass"),
                         ("divergent", "divergent"), ("missing", "missing"),
                         ("unknown", "unknown"))
        if k == "total" or counts[k])

    parts = [
        "<!DOCTYPE html>",
        '<html lang="en"><head><meta charset="utf-8">',
        '<meta name="viewport" content="width=device-width, initial-scale=1">',
        f"<title>{esc(title)}</title><style>{CSS}</style></head><body>",
        f"<h1>{esc(title)}</h1>",
        f'<p class="sub">Source: <code>{esc(report.source_name)}</code> · '
        f"generated {esc(report.generated_at)}</p>",
        f'<div class="verdict {esc(report.verdict)}">{esc(headline)}'
        f"<small>{esc(explanation)}</small></div>",
        f'<div class="counts">{count_boxes}</div>',
        _kv_table("Run metadata", report.metadata),
        _kv_table("Thresholds / tolerances", report.thresholds),
        _aggregate_rows(report.frames),
    ]
    if report.declared_summary:
        declared = {k: v for k, v in report.declared_summary.items()}
        parts.append(_kv_table("Summary declared by compare_frames", declared))

    parts.append("<h2>Divergent frames (worst first)</h2>")
    if not divergent:
        parts.append("<p>No divergent, missing or unknown frames.</p>")
    else:
        parts.append(
            '<p class="filters">'
            '<button data-filter="all" aria-pressed="true">All shown</button>'
            '<button data-filter="divergent" aria-pressed="false">Divergent</button>'
            '<button data-filter="missing" aria-pressed="false">Missing</button>'
            '<button data-filter="unknown" aria-pressed="false">Unknown</button></p>')
        parts.extend(_frame_card(f, resolver) for f in shown)
        if truncated:
            parts.append(
                f"<p>… {truncated} more divergent frame(s) not shown "
                f"(--max-frames {max_frames}); see the source JSON.</p>")

    if passing:
        listed = passing if max_frames <= 0 else passing[:max_frames]
        rows = "".join(
            f"<tr><td>{esc(f.label)}</td><td>"
            + esc("; ".join(fmt_metric(k, v) for k, v in f.metrics.items())
                  or "—")
            + "</td></tr>" for f in listed)
        parts.append(
            f"<details><summary>{len(passing)} passing frame(s)</summary>"
            f"<table><tr><th>Frame</th><th>Metrics</th></tr>{rows}</table>"
            "</details>")

    parts.append(
        "<footer>Generated by <code>tests/render-benchmark/evidence_report.py</code> "
        "(mcplive Phase 16). Golden frames are only updated by an explicit, "
        "reviewed change.</footer>")
    parts.append(f"<script>{JS}</script></body></html>")
    return "\n".join(p for p in parts if p) + "\n"


def render_summary_md(report: Report, html_name: str) -> str:
    counts = report.counts()
    icon = {"fail": "❌", "pass": "✅", "inconclusive": "⚠️"}[report.verdict]
    lines = [
        f"## {icon} Render regression: {report.verdict.upper()}",
        "",
        f"- Frames compared: **{counts['total']}** · pass {counts['pass']} · "
        f"divergent {counts['divergent']} · missing {counts['missing']}"
        + (f" · unknown {counts['unknown']}" if counts["unknown"] else ""),
    ]
    worst = sorted((f for f in report.frames if f.status == "divergent"),
                   key=Frame.severity)[:5]
    for f in worst:
        metrics = "; ".join(fmt_metric(k, v) for k, v in f.metrics.items())
        lines.append(f"- Worst: {f.label}" + (f" — {metrics}" if metrics else ""))
    lines += ["", f"Full visual evidence: `{html_name}` (CI artifact).", ""]
    return "\n".join(lines)


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        description="Build an HTML evidence report from compare_frames JSON.")
    ap.add_argument("compare_json", help="JSON written by compare_frames")
    ap.add_argument("-o", "--output", default="evidence-report.html",
                    help="HTML output path (default: %(default)s)")
    ap.add_argument("--title", default="Render regression evidence",
                    help="page title (default: %(default)s)")
    ap.add_argument("--base-dir",
                    help="extra directory to resolve image paths against")
    ap.add_argument("--no-embed", action="store_true",
                    help="link images instead of embedding them as base64")
    ap.add_argument("--max-embed-mb", type=float, default=4.0,
                    help="per-image embed cap in MB (default: %(default)s)")
    ap.add_argument("--max-frames", type=int, default=200,
                    help="max divergent frame cards, worst first; "
                         "0 = all (default: %(default)s)")
    ap.add_argument("--summary-md",
                    help="also write a short Markdown summary (PR comment)")
    ap.add_argument("--generated-at",
                    help="override the generated-at timestamp (reproducible runs)")
    ap.add_argument("--exit-code-on-fail", action="store_true",
                    help="exit 1 when the verdict is fail (default: always 0 "
                         "once the report is written)")
    args = ap.parse_args(argv)

    json_path = Path(args.compare_json)
    try:
        data = json.loads(json_path.read_text(encoding="utf-8"))
        report = parse_report(data, json_path.name, args.generated_at)
    except (OSError, ValueError) as exc:
        print(f"evidence_report: cannot read {json_path}: {exc}", file=sys.stderr)
        return 2

    output = Path(args.output)
    resolver = ImageResolver(
        json_dir=json_path.resolve().parent,
        base_dir=Path(args.base_dir).resolve() if args.base_dir else None,
        output_dir=output.resolve().parent,
        embed=not args.no_embed,
        max_embed_bytes=int(args.max_embed_mb * 1_000_000))
    try:
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text(render_html(report, resolver, args.title,
                                      args.max_frames), encoding="utf-8")
        if args.summary_md:
            Path(args.summary_md).write_text(
                render_summary_md(report, output.name), encoding="utf-8")
    except OSError as exc:
        print(f"evidence_report: cannot write output: {exc}", file=sys.stderr)
        return 2

    c = report.counts()
    print(f"evidence_report: verdict={report.verdict} total={c['total']} "
          f"pass={c['pass']} divergent={c['divergent']} "
          f"missing={c['missing']} -> {output}")
    if args.exit_code_on_fail and report.verdict == "fail":
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
