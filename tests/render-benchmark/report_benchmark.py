#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Aggregate render-benchmark JSON files into a publishable Markdown report.

Input is one or more JSON files produced by ``benchmark.py`` (same folder).
The canonical schema is documented in
``dev-docs/mcp/benchmark-publishing.md``; a few obvious field aliases are
accepted so older/ad-hoc runs still aggregate instead of being dropped.

Comparisons are only ever made within the same (machine, scenario) pair:
render times across different machines say nothing about a release.
Repeated runs of the same release on the same machine are collapsed to
their median, which is what gets compared and published.

Exit codes: 0 = report written, 1 = regression found and
``--fail-on-regression`` was given, 2 = bad input/usage.
"""

import argparse
import json
import math
import re
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from statistics import median

# Canonical field -> accepted aliases, in priority order.
ALIASES = {
    "release": ("release", "version", "tag"),
    "commit": ("commit", "git_commit", "sha", "revision"),
    "timestamp": ("timestamp", "date", "started_at", "generated_at"),
    "scenario": ("scenario", "name", "preset", "test", "project"),
    "render_time_s": ("render_time_s", "wall_time_s", "elapsed_s", "time_s", "duration_s_render"),
    "fps": ("fps", "frames_per_second", "render_fps"),
    "peak_memory_mb": ("peak_memory_mb", "memory_mb", "peak_rss_mb", "max_memory_mb"),
    "frames": ("frames", "frame_count", "total_frames"),
    "video_duration_s": ("video_duration_s", "timeline_duration_s", "clip_duration_s"),
}
RESULT_LIST_KEYS = ("results", "scenarios", "runs", "benchmarks")


@dataclass
class Run:
    release: str
    commit: str
    timestamp: str
    machine: str
    machine_detail: str
    scenario: str
    render_time_s: float | None
    fps: float | None
    peak_memory_mb: float | None
    frames: float | None
    video_duration_s: float | None
    source: str


@dataclass
class Point:
    """Median of every run of one release on one machine/scenario."""

    release: str
    commit: str
    timestamp: str
    machine: str
    machine_detail: str
    scenario: str
    runs: int
    render_time_s: float | None = None
    fps: float | None = None
    peak_memory_mb: float | None = None
    realtime_factor: float | None = None
    deltas: dict = field(default_factory=dict)  # metric -> % vs previous point
    regressions: list = field(default_factory=list)


def pick(obj, canonical):
    for key in ALIASES[canonical]:
        if isinstance(obj, dict) and obj.get(key) not in (None, ""):
            return obj[key]
    return None


def as_float(value):
    try:
        number = float(value)
    except (TypeError, ValueError):
        return None
    return number if math.isfinite(number) and number > 0 else None


def machine_of(obj):
    machine = obj.get("machine") or obj.get("host") or obj.get("system") or {}
    if isinstance(machine, str):
        return machine, ""
    if not isinstance(machine, dict):
        return "unknown", ""
    name = machine.get("name") or machine.get("hostname") or machine.get("id") or "unknown"
    detail_bits = []
    for key, label in (("cpu", None), ("cores", "{} cores"), ("ram_gb", "{} GB RAM"),
                       ("gpu", None), ("os", None)):
        if machine.get(key) not in (None, ""):
            detail_bits.append(label.format(machine[key]) if label else str(machine[key]))
    return str(name), ", ".join(detail_bits)


def runs_from_document(doc, source, warnings):
    """Yield Run objects from one parsed JSON document (dict or list)."""
    if isinstance(doc, list):
        documents = doc
    elif isinstance(doc, dict):
        documents = [doc]
    else:
        warnings.append(f"{source}: top level is not an object/list, skipped")
        return
    for doc in documents:
        if not isinstance(doc, dict):
            warnings.append(f"{source}: entry is not an object, skipped")
            continue
        results = None
        for key in RESULT_LIST_KEYS:
            if isinstance(doc.get(key), list):
                results = doc[key]
                break
        # A flat document (metrics at top level) is a single-result run.
        entries = results if results is not None else [doc]
        machine, detail = machine_of(doc)
        for entry in entries:
            if not isinstance(entry, dict):
                warnings.append(f"{source}: result entry is not an object, skipped")
                continue
            merged = {**doc, **entry}  # per-result fields win over run-level
            entry_machine, entry_detail = machine_of(entry)
            if entry_machine != "unknown":
                machine, detail = entry_machine, entry_detail
            render_time = as_float(pick(merged, "render_time_s"))
            frames = as_float(pick(merged, "frames"))
            fps = as_float(pick(merged, "fps"))
            if fps is None and frames and render_time:
                fps = frames / render_time
            if render_time is None and fps is None:
                warnings.append(
                    f"{source}: result {pick(merged, 'scenario')!r} has neither "
                    "render time nor fps, skipped")
                continue
            yield Run(
                release=str(pick(merged, "release") or "unknown"),
                commit=str(pick(merged, "commit") or ""),
                timestamp=str(pick(merged, "timestamp") or ""),
                machine=machine,
                machine_detail=detail,
                scenario=str(pick(merged, "scenario") or "render"),
                render_time_s=render_time,
                fps=fps,
                peak_memory_mb=as_float(pick(merged, "peak_memory_mb")),
                frames=frames,
                video_duration_s=as_float(pick(merged, "video_duration_s")),
                source=source,
            )


def natural_key(text):
    """Sort key where embedded numbers compare numerically (0.9 < 0.10)."""
    return [int(part) if part.isdigit() else part
            for part in re.split(r"(\d+)", str(text))]


def point_sort_key(point):
    # Chronological when timestamps exist, release order as tiebreak/fallback.
    return (point.timestamp or "", natural_key(point.release), point.commit)


def aggregate(runs):
    groups = defaultdict(list)
    for run in runs:
        groups[(run.machine, run.scenario, run.release)].append(run)
    points = []
    for (machine, scenario, release), group in groups.items():
        def med(attr):
            values = [getattr(r, attr) for r in group if getattr(r, attr) is not None]
            return median(values) if values else None

        render_time, video_duration = med("render_time_s"), med("video_duration_s")
        points.append(Point(
            release=release,
            commit=next((r.commit for r in group if r.commit), ""),
            timestamp=min((r.timestamp for r in group if r.timestamp), default=""),
            machine=machine,
            machine_detail=next((r.machine_detail for r in group if r.machine_detail), ""),
            scenario=scenario,
            runs=len(group),
            render_time_s=render_time,
            fps=med("fps"),
            peak_memory_mb=med("peak_memory_mb"),
            realtime_factor=(video_duration / render_time
                             if video_duration and render_time else None),
        ))
    return points


# metric -> (label, higher_is_better)
METRICS = {
    "render_time_s": ("render time", False),
    "fps": ("fps", True),
    "peak_memory_mb": ("peak memory", False),
}


def compare(points, threshold, memory_threshold, baseline_release=None):
    """Fill deltas/regressions by comparing each point to its predecessor
    on the same machine+scenario (or to the baseline release, if given)."""
    series = defaultdict(list)
    for point in points:
        series[(point.machine, point.scenario)].append(point)
    for group in series.values():
        group.sort(key=point_sort_key)
        baseline = None
        if baseline_release:
            baseline = next((p for p in group if p.release == baseline_release), None)
        for index, point in enumerate(group):
            reference = baseline if baseline is not None else (
                group[index - 1] if index else None)
            if reference is None or reference is point:
                continue
            for metric, (label, higher_is_better) in METRICS.items():
                current, previous = getattr(point, metric), getattr(reference, metric)
                if current is None or previous is None:
                    continue
                delta = (current - previous) / previous * 100.0
                point.deltas[metric] = delta
                limit = memory_threshold if metric == "peak_memory_mb" else threshold
                worsened = delta < -limit if higher_is_better else delta > limit
                if worsened:
                    point.regressions.append(
                        f"{label} {delta:+.1f}% vs {reference.release} "
                        f"(limit {limit:g}%)")
    return series


def esc(text):
    return str(text).replace("|", "\\|").replace("\n", " ")


def fmt(value, digits=2):
    return "—" if value is None else f"{value:.{digits}f}"


def fmt_delta(point, metric):
    delta = point.deltas.get(metric)
    if delta is None:
        return "—"
    arrow = "▲" if delta > 0 else ("▼" if delta < 0 else "■")
    return f"{arrow} {delta:+.1f}%"


def status(point):
    return "⚠️ regression" if point.regressions else "ok"


def render_markdown(series, threshold, memory_threshold, baseline_release, title):
    points = [p for group in series.values() for p in group]
    releases = sorted({p.release for p in points}, key=natural_key)
    machines = sorted({p.machine for p in points})
    flagged = [p for p in points if p.regressions]
    reference = (f"baseline release {baseline_release}" if baseline_release
                 else "the previous release on the same machine")

    lines = [f"# {title}", ""]
    lines.append(
        f"Median of repeated runs per release/machine/scenario. Deltas are "
        f"against {reference}; machines are never compared with each other. "
        f"A regression is render time or fps worsening by more than "
        f"{threshold:g}% (peak memory: {memory_threshold:g}%). "
        f"Lower render time/memory is better; higher fps is better.")
    lines += ["", "## Summary", ""]
    if flagged:
        signals = sum(len(p.regressions) for p in flagged)
        lines.append(f"⚠️ **{signals} regression signal(s) in "
                     f"{len(flagged)} release/machine point(s):**")
        lines.append("")
        for point in sorted(flagged, key=lambda p: (p.machine, p.scenario,
                                                    point_sort_key(p))):
            for reason in point.regressions:
                lines.append(f"- `{esc(point.release)}` on {esc(point.machine)} "
                             f"({esc(point.scenario)}): {reason}")
    else:
        lines.append("✅ No regressions above the threshold.")
    lines.append("")
    lines.append(f"Releases: {', '.join(f'`{r}`' for r in releases)} · "
                 f"Machines: {', '.join(machines)}")

    # Latest point per machine/scenario: the table that goes in release notes.
    lines += ["", "## Latest per machine", "",
              "| Machine | Scenario | Release | Commit | Render time (s) | "
              "Δ time | fps | Δ fps | Peak memory (MB) | Δ memory | Runs | Status |",
              "|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|"]
    for (machine, scenario), group in sorted(series.items()):
        point = group[-1]
        lines.append(
            f"| {esc(machine)} | {esc(scenario)} | {esc(point.release)} | "
            f"`{esc(point.commit[:12])}` | {fmt(point.render_time_s)} | "
            f"{fmt_delta(point, 'render_time_s')} | {fmt(point.fps, 1)} | "
            f"{fmt_delta(point, 'fps')} | {fmt(point.peak_memory_mb, 0)} | "
            f"{fmt_delta(point, 'peak_memory_mb')} | {point.runs} | {status(point)} |")

    # Release x (machine, scenario) matrix of render times.
    lines += ["", "## Render time by release (s, median)", "",
              "| Machine | Scenario | " + " | ".join(esc(r) for r in releases) + " |",
              "|---|---|" + "---:|" * len(releases)]
    for (machine, scenario), group in sorted(series.items()):
        by_release = {p.release: p for p in group}
        cells = []
        for release in releases:
            point = by_release.get(release)
            if point is None or point.render_time_s is None:
                cells.append("—")
            else:
                mark = " ⚠️" if point.regressions else ""
                cells.append(f"{point.render_time_s:.2f}{mark}")
        lines.append(f"| {esc(machine)} | {esc(scenario)} | " + " | ".join(cells) + " |")

    lines += ["", "## Full history", "",
              "| Release | Commit | Date | Machine | Scenario | Render time (s) | "
              "Δ time | fps | Peak memory (MB) | Realtime × | Runs | Status |",
              "|---|---|---|---|---|---:|---:|---:|---:|---:|---:|---|"]
    for point in sorted(points, key=lambda p: (point_sort_key(p), p.machine, p.scenario)):
        lines.append(
            f"| {esc(point.release)} | `{esc(point.commit[:12])}` | "
            f"{esc(point.timestamp[:10]) or '—'} | {esc(point.machine)} | "
            f"{esc(point.scenario)} | {fmt(point.render_time_s)} | "
            f"{fmt_delta(point, 'render_time_s')} | {fmt(point.fps, 1)} | "
            f"{fmt(point.peak_memory_mb, 0)} | {fmt(point.realtime_factor)} | "
            f"{point.runs} | {status(point)} |")

    details = sorted({(p.machine, p.machine_detail) for p in points if p.machine_detail})
    if details:
        lines += ["", "## Machines", ""]
        lines += [f"- **{esc(machine)}**: {esc(detail)}" for machine, detail in details]
    lines.append("")
    return "\n".join(lines), flagged


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Aggregate render-benchmark JSON files into a Markdown report.")
    parser.add_argument("inputs", nargs="+", metavar="JSON",
                        help="benchmark.py JSON file(s); directories are scanned "
                             "for *.json (non-recursive)")
    parser.add_argument("-o", "--output", help="write Markdown here (default: stdout)")
    parser.add_argument("--threshold", type=float, default=10.0, metavar="PCT",
                        help="regression threshold for render time/fps, in %% "
                             "(default: 10)")
    parser.add_argument("--memory-threshold", type=float, default=None, metavar="PCT",
                        help="regression threshold for peak memory, in %% "
                             "(default: same as --threshold)")
    parser.add_argument("--baseline", metavar="RELEASE",
                        help="compare every release against this one instead of "
                             "against its predecessor")
    parser.add_argument("--fail-on-regression", action="store_true",
                        help="exit 1 if any regression is flagged (for CI)")
    parser.add_argument("--title", default="Render benchmark",
                        help="report title (default: 'Render benchmark')")
    args = parser.parse_args(argv)
    if args.threshold < 0 or (args.memory_threshold is not None
                              and args.memory_threshold < 0):
        parser.error("thresholds must be >= 0")
    memory_threshold = (args.threshold if args.memory_threshold is None
                        else args.memory_threshold)

    paths = []
    for item in args.inputs:
        path = Path(item)
        if path.is_dir():
            paths += sorted(path.glob("*.json"))
        elif path.is_file():
            paths.append(path)
        else:
            print(f"error: no such file or directory: {item}", file=sys.stderr)
            return 2
    if not paths:
        print("error: no JSON files found in the given inputs", file=sys.stderr)
        return 2

    warnings, runs = [], []
    for path in paths:
        try:
            document = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            print(f"error: {path}: {error}", file=sys.stderr)
            return 2
        runs += runs_from_document(document, str(path), warnings)
    for warning in warnings:
        print(f"warning: {warning}", file=sys.stderr)
    if not runs:
        print("error: no usable benchmark results in the inputs", file=sys.stderr)
        return 2

    series = compare(aggregate(runs), args.threshold, memory_threshold, args.baseline)
    if args.baseline and not any(p.release == args.baseline
                                 for group in series.values() for p in group):
        print(f"error: baseline release {args.baseline!r} not present in inputs",
              file=sys.stderr)
        return 2
    report, flagged = render_markdown(series, args.threshold, memory_threshold,
                                      args.baseline, args.title)
    if args.output:
        Path(args.output).write_text(report, encoding="utf-8")
    else:
        sys.stdout.write(report)
    for point in flagged:
        for reason in point.regressions:
            print(f"REGRESSION: {point.release} on {point.machine} "
                  f"({point.scenario}): {reason}", file=sys.stderr)
    return 1 if flagged and args.fail_on_regression else 0


if __name__ == "__main__":
    sys.exit(main())
