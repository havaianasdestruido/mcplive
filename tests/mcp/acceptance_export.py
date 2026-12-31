#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Phase 13 acceptance: GUI x MCP export parity, checked with ffprobe.

The PLAN acceptance for Phase 13 is: export the same project through the
GUI and through the MCP with the same options and get ffprobe-identical
parameters. This script is the executable form of that check. Stdlib
only; needs ffprobe (ffmpeg) on PATH.

Modes (combine freely):

1. Compare two already-exported files (the GUI export vs the MCP export):

     acceptance_export.py --gui-output gui.mp4 --mcp-output mcp.mp4

   Compares, per stream kind: container format family, video codec,
   width, height, fps (rational, tolerance), pix_fmt, audio codec,
   sample_rate, channels, subtitle stream count, and duration
   (tolerance: max(0.15s, 1 frame)). Bitrate/file size are reported but
   NOT required identical (encoder threading makes them differ run to
   run even GUI x GUI).

2. Drive the MCP server to produce the MCP side, then check it:

     acceptance_export.py --server "kdenlive --mcp" \
         --project projeto.kdenlive --mcp-output /tmp/mcp.mp4 \
         --export '{"platform":"reels"}' --gui-output gui.mp4

   Speaks newline JSON-RPC on stdio: initialize, project open (or
   --media to build a one-clip project from a media file), render start
   with the given preset/format/export/from-to options, polls render
   status until completed/failed/cancelled (timeout), then ffprobes.
   --dry-run-only stops after a render dry_run and prints the plan.

3. Expectation checks on a single file (no GUI twin needed):

     acceptance_export.py --mcp-output mcp.mp4 \
         --expect width=1080,height=1920,video_codec=h264,fps=30

Exit codes: 0 = every check passed, 1 = a check failed (diff printed),
2 = usage/environment error (no ffprobe, server died, bad JSON...).
--report-json PATH also writes the machine-readable report.

4. Case matrix (Phase 13 a16): --cases/--case/--probe-only/
   --gui-reference/--out-dir/--require-audio/--no-set-roots select the
   reels/youtube/custom/trecho/mp3 matrix mode (new project, import
   --media, dry_run param checks, render, poll, server validation +
   independent ffprobe; --gui-reference compares GUI x MCP).
"""

import argparse
import json
import os
import select
import shlex
import subprocess
import sys
import tempfile
import time
from fractions import Fraction
from pathlib import Path


def fail_env(message):
    print(f"acceptance_export: {message}", file=sys.stderr)
    return 2


# ---------------------------------------------------------------- ffprobe

def probe(path):
    """Return a normalized parameter dict for one media file, or raise."""
    proc = subprocess.run(
        ["ffprobe", "-v", "error", "-show_format", "-show_streams",
         "-of", "json", str(path)],
        capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"ffprobe failed on {path}: {proc.stderr.strip()[:400]}")
    root = json.loads(proc.stdout or "{}")
    fmt = root.get("format", {})
    out = {
        "path": str(path),
        "format_name": fmt.get("format_name", ""),
        "duration_seconds": float(fmt.get("duration") or 0),
        "size_bytes": int(fmt.get("size") or 0),
        "bit_rate": int(fmt.get("bit_rate") or 0),
        "video": None, "audio": None, "subtitle_count": 0,
        "stream_count": len(root.get("streams", [])),
    }
    for stream in root.get("streams", []):
        kind = stream.get("codec_type")
        if kind == "video" and out["video"] is None:
            rate = stream.get("avg_frame_rate") or stream.get("r_frame_rate") or "0/1"
            try:
                fps = Fraction(rate)
            except (ValueError, ZeroDivisionError):
                fps = Fraction(0, 1)
            out["video"] = {
                "codec": stream.get("codec_name", ""),
                "width": int(stream.get("width") or 0),
                "height": int(stream.get("height") or 0),
                "fps": float(fps),
                "fps_rational": f"{fps.numerator}/{fps.denominator}",
                "pix_fmt": stream.get("pix_fmt", ""),
                "bit_rate": int(stream.get("bit_rate") or 0),
            }
        elif kind == "audio" and out["audio"] is None:
            out["audio"] = {
                "codec": stream.get("codec_name", ""),
                "sample_rate": int(stream.get("sample_rate") or 0),
                "channels": int(stream.get("channels") or 0),
                "bit_rate": int(stream.get("bit_rate") or 0),
            }
        elif kind == "subtitle":
            out["subtitle_count"] += 1
    return out


def format_family(format_name):
    """ffprobe format_name is a comma list ('mov,mp4,m4a,...'); the family
    is what GUI x MCP parity can promise, not the exact string."""
    names = set(format_name.split(","))
    for family in ("matroska", "webm", "mp4", "mov", "mp3", "wav", "ogg"):
        if family in names:
            return "mp4" if family == "mov" else family
    return format_name


def compare(gui, mcp):
    """Return (checks, failures): one entry per compared parameter."""
    checks = []

    def check(name, left, right, ok):
        checks.append({"parameter": name, "gui": left, "mcp": right, "ok": bool(ok)})

    check("format_family", format_family(gui["format_name"]),
          format_family(mcp["format_name"]),
          format_family(gui["format_name"]) == format_family(mcp["format_name"]))
    check("stream_count", gui["stream_count"], mcp["stream_count"],
          gui["stream_count"] == mcp["stream_count"])
    check("subtitle_count", gui["subtitle_count"], mcp["subtitle_count"],
          gui["subtitle_count"] == mcp["subtitle_count"])
    fps = (mcp["video"] or {}).get("fps") or 25.0
    tol = max(0.15, 1.0 / fps)
    check("duration_seconds", gui["duration_seconds"], mcp["duration_seconds"],
          abs(gui["duration_seconds"] - mcp["duration_seconds"]) <= tol)
    for kind in ("video", "audio"):
        left, right = gui[kind], mcp[kind]
        check(f"{kind}_present", left is not None, right is not None,
              (left is None) == (right is None))
        if left is None or right is None:
            continue
        for key in left:
            if key == "bit_rate":
                continue  # reported in the probe dump, never required equal
            if key == "fps":
                check("video.fps", left[key], right[key],
                      abs(left[key] - right[key]) <= 0.01)
            else:
                check(f"{kind}.{key}", left[key], right[key], left[key] == right[key])
    return checks, [c for c in checks if not c["ok"]]


def check_expectations(probed, expect):
    """--expect width=1080,video_codec=h264,... against one probe dict."""
    flat = {
        "format": format_family(probed["format_name"]),
        "duration_seconds": probed["duration_seconds"],
        "subtitle_count": probed["subtitle_count"],
        "stream_count": probed["stream_count"],
    }
    if probed["video"]:
        flat.update({"video_codec": probed["video"]["codec"],
                     "width": probed["video"]["width"],
                     "height": probed["video"]["height"],
                     "fps": probed["video"]["fps"],
                     "pix_fmt": probed["video"]["pix_fmt"]})
    if probed["audio"]:
        flat.update({"audio_codec": probed["audio"]["codec"],
                     "sample_rate": probed["audio"]["sample_rate"],
                     "channels": probed["audio"]["channels"]})
    checks = []
    for key, want in expect.items():
        got = flat.get(key)
        if isinstance(got, float):
            ok = got is not None and abs(got - float(want)) <= 0.01
        elif isinstance(got, int):
            ok = got == int(want)
        else:
            ok = got is not None and str(got) == want
        checks.append({"parameter": f"expect.{key}", "gui": want, "mcp": got, "ok": ok})
    return checks, [c for c in checks if not c["ok"]]


# ---------------------------------------------------------------- MCP drive

class McpClient:
    """Minimal newline JSON-RPC client for the mcplive stdio server."""

    def __init__(self, command, timeout=120.0):
        self.timeout = timeout
        self.proc = subprocess.Popen(
            shlex.split(command), stdin=subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.next_id = 1

    def call(self, method, params):
        request_id = self.next_id
        self.next_id += 1
        line = json.dumps({"jsonrpc": "2.0", "id": request_id,
                           "method": method, "params": params})
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        deadline = time.time() + self.timeout
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"MCP server exited ({self.proc.returncode}) during {method}: "
                    f"{self.proc.stderr.read()[:400]}")
            # stdout is line-buffered JSON-RPC; notifications are skipped.
            ready, _, _ = select.select([self.proc.stdout], [], [], 1.0)
            if not ready:
                continue
            response_line = self.proc.stdout.readline()
            if not response_line:
                continue
            message = json.loads(response_line)
            if message.get("id") != request_id:
                continue
            if "error" in message:
                raise RuntimeError(f"{method} error: {json.dumps(message['error'])[:400]}")
            return message.get("result", {})
        raise RuntimeError(f"timeout ({self.timeout}s) waiting for {method}")

    def tool(self, name, arguments):
        result = self.call("tools/call", {"name": name, "arguments": arguments})
        structured = result.get("structuredContent", {})
        if result.get("isError"):
            text = ""
            for block in result.get("content", []):
                if block.get("type") == "text":
                    text = block.get("text", "")
                    break
            raise RuntimeError(f"tool {name} {arguments.get('action', '')} failed: {text[:400]}")
        return structured

    def close(self):
        try:
            self.proc.stdin.close()
            self.proc.wait(timeout=10)
        except Exception:
            self.proc.kill()


def drive_mcp_render(args):
    """Open/build the project, render via MCP, poll to a terminal state."""
    client = McpClient(args.server, timeout=args.timeout)
    try:
        client.call("initialize", {
            "protocolVersion": "2025-11-25", "capabilities": {},
            "clientInfo": {"name": "acceptance_export", "version": "1.0"}})
        if args.project:
            client.tool("project", {"action": "open", "path": str(Path(args.project).resolve())})
        elif args.media:
            client.tool("project", {"action": "new"})
            imported = client.tool("bin_import",
                                   {"paths": [str(Path(args.media).resolve())]})
            bin_id = imported["imported"][0]["id"]
            client.tool("clip_insert",
                        {"bin_id": bin_id, "track_id": "track:3", "frame": 0})
        else:
            raise RuntimeError("--server needs --project or --media to have something to render")

        start = {"action": "start",
                 "output_path": str(Path(args.mcp_output).resolve()),
                 "overwrite": True}
        if args.preset:
            start["preset"] = args.preset
        if args.format:
            start["format"] = args.format
        if args.export:
            start["export"] = json.loads(args.export)
        if args.from_frame is not None:
            start["from_frame"] = args.from_frame
        if args.to_frame is not None:
            start["to_frame"] = args.to_frame

        if args.dry_run_only:
            plan = client.tool("render", dict(start, dry_run=True))
            print(json.dumps({"dry_run_plan": plan}, indent=2, ensure_ascii=False))
            return None

        job = client.tool("render", start)
        job_id = job["job_id"]
        deadline = time.time() + args.render_timeout
        while time.time() < deadline:
            status = client.tool("render", {"action": "status", "job_id": job_id})
            state = status.get("state")
            if state == "completed":
                return status
            if state in ("failed", "cancelled"):
                raise RuntimeError(
                    f"render {state}: {status.get('error', 'no error text')} "
                    f"(validation={json.dumps(status.get('validation', {}))})")
            time.sleep(args.poll_interval)
        raise RuntimeError(f"render did not finish in {args.render_timeout}s "
                           f"(last state polled for job {job_id})")
    finally:
        client.close()


# ---------------------------------------------------------------- main

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--gui-output", help="file exported through the GUI")
    parser.add_argument("--mcp-output", help="file exported (or to export) through the MCP")
    parser.add_argument("--expect", default="",
                        help="comma list key=value checked on --mcp-output "
                             "(width,height,fps,video_codec,audio_codec,pix_fmt,"
                             "sample_rate,channels,format,subtitle_count,stream_count)")
    parser.add_argument("--server", help="MCP server command, e.g. 'kdenlive --mcp'")
    parser.add_argument("--project", help=".kdenlive project to open in the server")
    parser.add_argument("--media", help="media file: build a one-clip project instead")
    parser.add_argument("--preset", help="render preset name")
    parser.add_argument("--format", help="render format (mp4/mkv/webm/mov/mp3/wav)")
    parser.add_argument("--export", help="export options as JSON, e.g. '{\"platform\":\"reels\"}'")
    parser.add_argument("--from-frame", type=int)
    parser.add_argument("--to-frame", type=int)
    parser.add_argument("--dry-run-only", action="store_true",
                        help="print the render dry_run plan and stop (needs --server)")
    parser.add_argument("--timeout", type=float, default=120.0,
                        help="per JSON-RPC call timeout, seconds")
    parser.add_argument("--render-timeout", type=float, default=1800.0)
    parser.add_argument("--poll-interval", type=float, default=1.0)
    parser.add_argument("--report-json", help="also write the report to this path")
    args = parser.parse_args(argv)

    if not args.mcp_output and not args.gui_output:
        return fail_env("nothing to check: pass --mcp-output (and optionally "
                        "--gui-output / --server / --expect). See --help.")
    if args.server and not args.mcp_output:
        return fail_env("--server needs --mcp-output (where the MCP render goes).")
    if args.export:
        try:
            json.loads(args.export)
        except json.JSONDecodeError as exc:
            return fail_env(f"--export is not valid JSON: {exc}")

    report = {"checks": [], "failures": []}
    try:
        if args.server:
            status = drive_mcp_render(args)
            if args.dry_run_only:
                return 0
            report["render_status"] = status
        probes = {}
        for label, path in (("gui", args.gui_output), ("mcp", args.mcp_output)):
            if path:
                if not Path(path).exists():
                    return fail_env(f"{label} output does not exist: {path} "
                                    "(export it first, or pass --server to render via MCP)")
                probes[label] = probe(path)
        report["probes"] = probes
        if "gui" in probes and "mcp" in probes:
            checks, failures = compare(probes["gui"], probes["mcp"])
            report["checks"] += checks
            report["failures"] += failures
        if args.expect:
            if "mcp" not in probes:
                return fail_env("--expect checks --mcp-output; pass it too.")
            expect = dict(pair.split("=", 1) for pair in args.expect.split(",") if "=" in pair)
            checks, failures = check_expectations(probes["mcp"], expect)
            report["checks"] += checks
            report["failures"] += failures
    except (RuntimeError, json.JSONDecodeError, KeyError, IndexError) as exc:
        return fail_env(str(exc))
    except FileNotFoundError as exc:
        return fail_env(f"missing executable ({exc.filename}): ffprobe ships with ffmpeg; "
                        "install it and retry — do not trust an unverified render.")

    for check in report["checks"]:
        mark = "ok  " if check["ok"] else "FAIL"
        print(f"{mark} {check['parameter']}: gui/expected={check['gui']!r} mcp={check['mcp']!r}")
    if not report["checks"]:
        print("no comparisons requested (single file probed only):")
        print(json.dumps(report["probes"], indent=2, ensure_ascii=False))
    if args.report_json:
        Path(args.report_json).write_text(
            json.dumps(report, indent=2, ensure_ascii=False) + "\n")
    if report["failures"]:
        print(f"\n{len(report['failures'])} parameter(s) differ GUI x MCP — "
              "export parity NOT proven. See FAIL lines above.")
        return 1
    if report["checks"]:
        print(f"\nall {len(report['checks'])} parameter(s) match — export parity proven "
              "for this project/options pair.")
    return 0

# ------------------------------------------------- case matrix (a16)
HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]


class CaseClient:
    """Minimal newline JSON-RPC MCP client (same shape as harness.py)."""

    def __init__(self, command, env):
        self.proc = subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, env=env, cwd=str(REPO))
        self.next_id = 0

    def call(self, method, params=None, timeout=30):
        self.next_id += 1
        request = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            request["params"] = params
        self.proc.stdin.write(json.dumps(request) + "\n")
        self.proc.stdin.flush()
        deadline = time.time() + timeout
        while time.time() < deadline:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError("server closed stdout; stderr tail: "
                                   + self.proc.stderr.read()[-2000:])
            message = json.loads(line)  # stdout pollution = hard failure
            if message.get("id") == self.next_id:
                return message
        raise TimeoutError(f"no response to {method} in {timeout}s")

    def tool(self, name, arguments, timeout=30):
        message = self.call("tools/call",
                            {"name": name, "arguments": arguments}, timeout)
        if "error" in message:
            return {"_rpc_error": message["error"]}, True
        result = message.get("result") or {}
        structured = dict(result.get("structuredContent") or {})
        structured["_content_text"] = " ".join(
            part.get("text", "") for part in result.get("content") or []
            if isinstance(part, dict))
        return structured, bool(result.get("isError"))

    def close(self):
        try:
            self.proc.stdin.close()
            self.proc.wait(timeout=10)
        except Exception:
            self.proc.kill()


def ffprobe(path):
    proc = subprocess.run(
        ["ffprobe", "-v", "error", "-show_streams", "-show_format",
         "-of", "json", str(path)], capture_output=True, text=True,
        timeout=60)
    if proc.returncode != 0:
        raise RuntimeError(f"ffprobe failed on {path}: {proc.stderr[:500]}")
    return json.loads(proc.stdout)


def stream(probe, kind):
    for entry in probe.get("streams", []):
        if entry.get("codec_type") == kind:
            return entry
    return None


def fps_of(video):
    raw = video.get("avg_frame_rate") or video.get("r_frame_rate") or "0/1"
    num, _, den = raw.partition("/")
    return float(num) / float(den or 1)


# name, render args, dry_run params subset, ffprobe expectations
CASES = [
    ("reels", {"export": {"platform": "reels"}},
     {"width": "1080", "height": "1920", "crf": "20"},
     {"width": 1080, "height": 1920, "video_codec": "h264"}),
    ("youtube", {"export": {"platform": "youtube"}},
     {"width": "1920", "height": "1080", "crf": "18"},
     {"width": 1920, "height": 1080, "video_codec": "h264"}),
    ("custom", {"export": {"width": 640, "height": 360, "fps": 25,
                           "crf": 20, "video_codec": "libx264",
                           "audio_codec": "aac", "sample_rate": 48000,
                           "channels": 2, "encoder_preset": "veryfast",
                           "gop": 25, "pix_fmt": "yuv420p"}},
     {"width": "640", "height": "360", "r": "25", "ar": "48000", "ac": "2"},
     {"width": 640, "height": 360, "video_codec": "h264", "fps": 25,
      "pix_fmt": "yuv420p", "audio_codec": "aac", "sample_rate": 48000,
      "channels": 2}),
    ("trecho", {"export": {"platform": "square"},
                "from_frame": 0, "to_frame": 2},
     {"width": "1080", "height": "1080"},
     {"width": 1080, "height": 1080, "max_duration": 0.2}),
    ("mp3", {"format": "mp3", "export": {"audio_bitrate": "128k"}},
     {"f": "mp3", "ab": "128k"},
     {"audio_codec": "mp3", "no_video": True}),
]


class Checks:
    def __init__(self):
        self.failures = 0
        self.total = 0

    def check(self, ok, label, detail=""):
        self.total += 1
        print(f"{'PASS' if ok else 'FAIL'} acceptance: {label}"
              + (f" ({detail})" if detail and not ok else ""))
        if not ok:
            self.failures += 1
        return ok

    def warn(self, label):
        print(f"WARN acceptance: {label}")


def check_probe(checks, label, path, expect, require_audio):
    if not checks.check(Path(path).is_file() and Path(path).stat().st_size > 0,
                        f"{label}: output exists non-empty", str(path)):
        return None
    probe = ffprobe(path)
    video, audio = stream(probe, "video"), stream(probe, "audio")
    if expect.get("no_video"):
        checks.check(video is None, f"{label}: no video stream")
    elif "width" in expect:
        if checks.check(video is not None, f"{label}: has video stream"):
            checks.check(video.get("width") == expect["width"]
                         and video.get("height") == expect["height"],
                         f"{label}: {expect['width']}x{expect['height']}",
                         f"got {video.get('width')}x{video.get('height')}")
            if "video_codec" in expect:
                checks.check(video.get("codec_name") == expect["video_codec"],
                             f"{label}: video codec {expect['video_codec']}",
                             f"got {video.get('codec_name')}")
            if "fps" in expect:
                checks.check(abs(fps_of(video) - expect["fps"]) < 0.6,
                             f"{label}: fps ~{expect['fps']}",
                             f"got {fps_of(video)}")
            if "pix_fmt" in expect:
                checks.check(video.get("pix_fmt") == expect["pix_fmt"],
                             f"{label}: pix_fmt {expect['pix_fmt']}",
                             f"got {video.get('pix_fmt')}")
    if "audio_codec" in expect:
        if audio is None:
            if require_audio:
                checks.check(False, f"{label}: has audio stream")
            else:
                checks.warn(f"{label}: no audio stream (source may be "
                            "silent; --require-audio to enforce)")
        else:
            checks.check(audio.get("codec_name") == expect["audio_codec"],
                         f"{label}: audio codec {expect['audio_codec']}",
                         f"got {audio.get('codec_name')}")
            if "sample_rate" in expect:
                checks.check(int(audio.get("sample_rate") or 0)
                             == expect["sample_rate"],
                             f"{label}: sample_rate {expect['sample_rate']}",
                             f"got {audio.get('sample_rate')}")
            if "channels" in expect:
                checks.check(audio.get("channels") == expect["channels"],
                             f"{label}: channels {expect['channels']}",
                             f"got {audio.get('channels')}")
    if "max_duration" in expect:
        duration = float(probe.get("format", {}).get("duration") or 0)
        checks.check(0 < duration <= expect["max_duration"] + 0.05,
                     f"{label}: duration <= {expect['max_duration']}s",
                     f"got {duration}s")
    return probe


def compare_gui(checks, gui_path, mcp_path):
    """PLAN aceite: GUI export vs MCP export, ffprobe params identical."""
    gui, mcp = ffprobe(gui_path), ffprobe(mcp_path)
    for kind in ("video", "audio"):
        g, m = stream(gui, kind), stream(mcp, kind)
        if g is None and m is None:
            continue
        if not checks.check(g is not None and m is not None,
                            f"gui-vs-mcp: both have {kind} stream"):
            continue
        fields = (["codec_name", "width", "height", "pix_fmt"]
                  if kind == "video" else
                  ["codec_name", "sample_rate", "channels"])
        for field in fields:
            checks.check(g.get(field) == m.get(field),
                         f"gui-vs-mcp {kind}.{field} identical",
                         f"gui={g.get(field)} mcp={m.get(field)}")
        if kind == "video":
            checks.check(abs(fps_of(g) - fps_of(m)) < 0.6,
                         "gui-vs-mcp video fps identical",
                         f"gui={fps_of(g)} mcp={fps_of(m)}")


def main_cases():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cases", action="store_true",
                        help="run the a16 case matrix (this mode)")
    parser.add_argument("--server", default=os.environ.get("MCP_SERVER_CMD"),
                        help="MCP server command, e.g. './build/bin/kdenlive --mcp'")
    parser.add_argument("--media", default="tests/dataset/red.mp4")
    parser.add_argument("--out-dir", default=None)
    parser.add_argument("--timeout", type=int, default=300,
                        help="per-render poll timeout seconds")
    parser.add_argument("--case", action="append", default=None,
                        help="only this case name (repeatable)")
    parser.add_argument("--gui-reference", default=None,
                        help="GUI-exported file to ffprobe-compare with the "
                             "first MCP case output")
    parser.add_argument("--require-audio", action="store_true")
    parser.add_argument("--dry-run-only", action="store_true")
    parser.add_argument("--probe-only", default=None,
                        help="ffprobe-check an existing file and exit")
    parser.add_argument("--no-set-roots", action="store_true",
                        help="do not set MCPLIVE_MCP_ROOTS for the server")
    args = parser.parse_args()
    checks = Checks()

    if args.probe_only:
        check_probe(checks, "probe-only", args.probe_only,
                    {"width": 720, "height": 576, "video_codec": "h264"}
                    if Path(args.probe_only).name == "red.mp4" else {},
                    args.require_audio)
        print(f"acceptance: {checks.total - checks.failures}/{checks.total}")
        return 1 if checks.failures else 0
    if not args.server:
        parser.error("--server or MCP_SERVER_CMD is required "
                     "(e.g. --server './build/bin/kdenlive --mcp')")

    out_dir = Path(args.out_dir or tempfile.mkdtemp(prefix="mcplive-export-"))
    out_dir.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    if not args.no_set_roots and "MCPLIVE_MCP_ROOTS" not in env:
        env["MCPLIVE_MCP_ROOTS"] = os.pathsep.join(
            [str(out_dir), str(REPO), str(Path(args.media).resolve().parent)])
    env.setdefault("QT_QPA_PLATFORM", "offscreen")
    cases = [c for c in CASES if not args.case or c[0] in args.case]
    if not cases:
        parser.error(f"no case matches {args.case}; "
                     f"valid: {[c[0] for c in CASES]}")

    client = CaseClient(shlex.split(args.server), env)
    first_output = None
    try:
        client.call("initialize", {
            "protocolVersion": "2025-11-25", "capabilities": {},
            "clientInfo": {"name": "acceptance-export", "version": "0.1.0"}})
        _, err = client.tool("project", {"action": "new"})
        if not checks.check(not err, "project new"):
            return 1
        imported, err = client.tool("bin_import", {"paths": [args.media]})
        bin_id = ((imported.get("imported") or [{}])[0]).get("id")
        if not checks.check(not err and bool(bin_id), "bin_import media",
                            json.dumps(imported)[:300]):
            return 1
        _, err = client.tool("clip_insert", {"bin_id": bin_id,
                                             "track_id": "track:3",
                                             "frame": 0})
        if not checks.check(not err, "clip_insert"):
            return 1

        for name, render_args, want_params, expect in cases:
            ext = "mp3" if name == "mp3" else "mp4"
            output = out_dir / f"acceptance-{name}.{ext}"
            if output.exists():
                output.unlink()  # only inside our own out-dir
            base = {"action": "start", "output_path": str(output)}
            base.update(render_args)
            dry, err = client.tool("render", {**base, "dry_run": True})
            params = dry.get("params") or {}
            checks.check(not err and dry.get("dry_run") is True
                         and all(params.get(k) == v
                                 for k, v in want_params.items()),
                         f"{name}: dry_run params {want_params}",
                         f"err={err} params={params} {dry.get('_content_text','')[:200]}")
            if args.dry_run_only:
                continue
            started, err = client.tool("render", base)
            job_id = started.get("job_id")
            if not checks.check(not err and bool(job_id),
                                f"{name}: render start",
                                json.dumps(started)[:300]):
                continue
            deadline = time.time() + args.timeout
            status = {}
            while time.time() < deadline:
                status, err = client.tool("render", {"action": "status",
                                                     "job_id": job_id})
                if status.get("state") in ("completed", "failed", "cancelled"):
                    break
                time.sleep(0.5)
            checks.check(status.get("state") == "completed",
                         f"{name}: job completed",
                         f"state={status.get('state')} error={status.get('error')}")
            validation = status.get("validation") or {}
            checks.check(validation.get("ok") is True,
                         f"{name}: server ffprobe validation ok",
                         json.dumps(validation)[:300])
            check_probe(checks, name, output, expect, args.require_audio)
            if first_output is None:
                first_output = output
        if args.gui_reference and first_output and not args.dry_run_only:
            compare_gui(checks, args.gui_reference, first_output)
    finally:
        client.close()
    print(f"acceptance: {checks.total - checks.failures}/{checks.total} "
          f"checks passed; outputs in {out_dir}")
    return 1 if checks.failures else 0

if __name__ == "__main__":
    _case_flags = {"--cases", "--case", "--probe-only", "--gui-reference",
                   "--out-dir", "--require-audio", "--no-set-roots"}
    if any(arg.split("=", 1)[0] in _case_flags for arg in sys.argv[1:]):
        sys.exit(main_cases())
    sys.exit(main())
