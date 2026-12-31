#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Render benchmark runner for mcplive (Phase 16).

Renders a reference project (default: ``reference-5s.kdenlive`` next to this
script, override with ``--project``) several times and reports, per run and
in aggregate (median / min / mean / max):

- wall-clock render time,
- effective frames per second (rendered frames / wall time) and the
  realtime factor relative to the project profile frame rate,
- peak memory of the whole render process tree,
- CPU time of the process tree (best effort),
- output size and ffprobe metadata (when ffprobe is available).

Two backends:

``--backend mcp`` (default)
    Spawns a fresh ``kdenlive --mcp <project>`` headless server per
    repetition, speaks newline-delimited JSON-RPC 2.0 over stdio
    (``initialize`` -> ``tools/call`` render start -> poll render status
    until ``completed``/``failed``/``cancelled``).  A fresh server per
    repetition keeps the memory peak attributable to one render and keeps
    repetitions independent; server startup (spawn -> initialize reply,
    which includes opening the project) is timed separately and is *not*
    part of the render wall time.  Outputs use unique names with
    ``overwrite=false`` so no confirmation/elicitation flow is triggered.
    ``MCPLIVE_MCP_ROOTS`` is extended with the project and output
    directories so the render output is inside the allowed roots.

``--backend melt``
    Runs ``melt <project> -consumer avformat target=<output> ...``
    directly.  This measures MLT alone (no editor, no snapshot), which is
    useful to tell editor overhead apart from MLT/encoder cost.  Wall time
    is spawn -> exit; there is no separable startup phase.

Memory measurement: on Linux the process tree (root + descendants) is
sampled from /proc every ``--sample-interval`` seconds.  The primary peak
is the sum of PSS (``smaps_rollup``) when available for every process in
the tree, otherwise the sum of RSS (which double-counts shared pages --
the method used is recorded in the JSON).  ``ru_maxrss`` of waited-for
direct children is recorded as a cross-check; note it does not cover
grandchildren (kdenlive_render/melt under the MCP server), so the /proc
tree peak is the comparable number.  On non-Linux platforms only the
rusage figure is available.

Results are printed as a human summary and can be written as versioned
JSON (``--json-out PATH`` and/or ``--json`` for stdout) so numbers stay
comparable across versions and machines.  The JSON records the project
hash, profile, backend, encoder settings, environment (OS/CPU/RAM) and
every individual run, not just the aggregate.

Exit codes: 0 = all measured repetitions succeeded (or ``--dry-run``),
1 = at least one repetition failed / timed out (JSON is still written;
pass ``--allow-failures`` to exit 0 anyway), 2 = usage/configuration
error (missing project or binary, invalid flag combination).

Python 3 standard library only.

Examples:
    # Default project, MCP backend, 5 repetitions + 1 warmup:
    python3 tests/render-benchmark/benchmark.py --json-out bench.json

    # Explicit project/binary (e.g. a build tree), melt backend:
    python3 tests/render-benchmark/benchmark.py \
        --project tests/render-benchmark/reference-5s.kdenlive \
        --backend melt --melt-bin /path/to/melt -n 3 --warmup 0

    # Show the plan without rendering anything:
    python3 tests/render-benchmark/benchmark.py --dry-run
"""

import argparse
import hashlib
import json
import os
import platform
import queue
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import xml.etree.ElementTree as ET
from collections import deque
from datetime import datetime, timezone
from pathlib import Path

SCHEMA = "mcplive.render-benchmark"
SCHEMA_VERSION = 1
HERE = Path(__file__).resolve().parent
DEFAULT_PROJECT = HERE / "reference-5s.kdenlive"
PROTOCOL_VERSION = "2025-11-25"

# Encoder defaults mirror the MCP render tool's built-in "mp4" format
# (src/mcp/tools/render_tools.cpp) so MCP and melt runs are comparable.
FORMAT_PARAMS = {
    "mp4": {"f": "mp4", "vcodec": "libx264", "crf": "23",
            "acodec": "aac", "ab": "160k", "movflags": "+faststart"},
    "mkv": {"f": "matroska", "vcodec": "libx264", "crf": "23",
            "acodec": "aac", "ab": "160k"},
    "webm": {"f": "webm", "vcodec": "libvpx-vp9", "crf": "30",
             "acodec": "libopus"},
    "mov": {"f": "mov", "vcodec": "libx264", "crf": "18", "acodec": "aac"},
    "mp3": {"f": "mp3", "acodec": "libmp3lame", "ab": "192k"},
    "wav": {"f": "wav", "acodec": "pcm_s16le"},
}


# --------------------------------------------------------------------------
# Project metadata (profile / duration estimate / hash)
# --------------------------------------------------------------------------

def _parse_mlt_time(value, fps):
    """MLT in/out attribute -> frame count (int frames or HH:MM:SS.mmm)."""
    if value is None:
        return None
    value = value.strip()
    if re.fullmatch(r"-?\d+", value):
        return int(value)
    match = re.fullmatch(r"(?:(\d+):)?(\d{1,2}):(\d{2})(?:[.:](\d+))?", value)
    if match and fps:
        hours = int(match.group(1) or 0)
        minutes = int(match.group(2))
        seconds = int(match.group(3))
        frac = match.group(4) or "0"
        # MLT writes milliseconds (3 digits) or frame fraction; treat a
        # 1-2 digit fraction as centiseconds-ish decimal seconds.
        seconds_float = hours * 3600 + minutes * 60 + seconds
        seconds_float += int(frac) / (10 ** len(frac))
        return int(round(seconds_float * fps))
    return None


def project_metadata(path):
    """Best-effort profile/duration/hash of a .kdenlive (MLT XML) project.

    Never raises: unreadable/non-XML projects yield null fields and the
    render itself (or --frames) remains the source of truth.
    """
    meta = {
        "path": str(path),
        "exists": path.is_file(),
        "size_bytes": None,
        "sha256": None,
        "profile": None,
        "estimated_frames": None,
        "estimated_frames_source": None,
    }
    if not meta["exists"]:
        return meta
    try:
        data = path.read_bytes()
        meta["size_bytes"] = len(data)
        meta["sha256"] = hashlib.sha256(data).hexdigest()
        root = ET.fromstring(data)
    except (OSError, ET.ParseError):
        return meta

    fps = None
    profile_el = root.find("profile")
    if profile_el is not None:
        def _int(name):
            try:
                return int(profile_el.get(name))
            except (TypeError, ValueError):
                return None
        num, den = _int("frame_rate_num"), _int("frame_rate_den")
        if num and den:
            fps = num / den
        meta["profile"] = {
            "width": _int("width"),
            "height": _int("height"),
            "frame_rate_num": num,
            "frame_rate_den": den,
            "fps": fps,
            "description": profile_el.get("description"),
        }

    # Duration estimate: out-point of the element the root producer points
    # at (the main timeline tractor); fall back to the largest tractor out.
    candidates = []
    root_producer = root.get("producer")
    for el in root.iter():
        if el.tag not in ("tractor", "playlist", "producer"):
            continue
        out_frame = _parse_mlt_time(el.get("out"), fps)
        if out_frame is None:
            continue
        in_frame = _parse_mlt_time(el.get("in"), fps) or 0
        length = out_frame - in_frame + 1
        if root_producer and el.get("id") == root_producer:
            candidates.append((2, length, f"root producer {root_producer!r} out-point"))
        elif el.tag == "tractor":
            candidates.append((1, length, "largest tractor out-point"))
    if candidates:
        candidates.sort(key=lambda item: (item[0], item[1]), reverse=True)
        meta["estimated_frames"] = candidates[0][1]
        meta["estimated_frames_source"] = candidates[0][2]
    return meta


def environment_metadata():
    env = {
        "platform": platform.platform(),
        "system": platform.system(),
        "machine": platform.machine(),
        "python": platform.python_version(),
        "cpu_count": os.cpu_count(),
        "cpu_model": None,
        "total_ram_bytes": None,
    }
    try:  # Linux niceties; absent elsewhere.
        for line in Path("/proc/cpuinfo").read_text(errors="replace").splitlines():
            if line.startswith("model name"):
                env["cpu_model"] = line.split(":", 1)[1].strip()
                break
        for line in Path("/proc/meminfo").read_text(errors="replace").splitlines():
            if line.startswith("MemTotal:"):
                env["total_ram_bytes"] = int(line.split()[1]) * 1024
                break
    except OSError:
        pass
    return env


# --------------------------------------------------------------------------
# Process-tree memory / CPU sampling (Linux /proc, rusage fallback)
# --------------------------------------------------------------------------

class TreeSampler(threading.Thread):
    """Sample summed PSS/RSS and CPU ticks of a process tree via /proc."""

    def __init__(self, root_pid, interval):
        super().__init__(daemon=True, name="tree-sampler")
        self.root_pid = root_pid
        self.interval = interval
        self._stop_event = threading.Event()
        self.samples = 0
        self.peak_pss_bytes = None
        self.peak_rss_sum_bytes = None
        self.peak_single_rss_bytes = None
        self.cpu_ticks = None  # max cumulative utime+stime over the tree

    def stop(self):
        self._stop_event.set()
        self.join(timeout=2.0)

    def _snapshot(self):
        page_size = os.sysconf("SC_PAGE_SIZE")
        ppid_of, rss_of, ticks_of = {}, {}, {}
        try:
            pids = [int(name) for name in os.listdir("/proc") if name.isdigit()]
        except OSError:
            return
        for pid in pids:
            try:
                stat = Path(f"/proc/{pid}/stat").read_text(errors="replace")
                # comm (field 2) may contain spaces/parens: split after ')'.
                rest = stat[stat.rindex(")") + 2:].split()
                ppid_of[pid] = int(rest[1])            # field 4
                ticks_of[pid] = int(rest[11]) + int(rest[12])  # utime+stime
                statm = Path(f"/proc/{pid}/statm").read_text().split()
                rss_of[pid] = int(statm[1]) * page_size
            except (OSError, ValueError, IndexError):
                continue
        if self.root_pid not in ppid_of:
            return
        tree, frontier = [], [self.root_pid]
        children = {}
        for pid, ppid in ppid_of.items():
            children.setdefault(ppid, []).append(pid)
        while frontier:
            pid = frontier.pop()
            if pid in rss_of:
                tree.append(pid)
                frontier.extend(children.get(pid, []))
        if not tree:
            return
        self.samples += 1
        rss_sum = sum(rss_of[pid] for pid in tree)
        self.peak_rss_sum_bytes = max(self.peak_rss_sum_bytes or 0, rss_sum)
        self.peak_single_rss_bytes = max(
            self.peak_single_rss_bytes or 0, max(rss_of[pid] for pid in tree))
        ticks = sum(ticks_of.get(pid, 0) for pid in tree)
        self.cpu_ticks = max(self.cpu_ticks or 0, ticks)
        # PSS: only meaningful summed when every process reports it.
        pss_sum = 0
        for pid in tree:
            try:
                for line in Path(f"/proc/{pid}/smaps_rollup").read_text(
                        errors="replace").splitlines():
                    if line.startswith("Pss:"):
                        pss_sum += int(line.split()[1]) * 1024
                        break
                else:
                    raise OSError("no Pss line")
            except (OSError, ValueError, IndexError):
                pss_sum = None
                break
        if pss_sum is not None:
            self.peak_pss_bytes = max(self.peak_pss_bytes or 0, pss_sum)

    def run(self):
        if not Path("/proc").is_dir():
            return
        while not self._stop_event.is_set():
            self._snapshot()
            self._stop_event.wait(self.interval)
        self._snapshot()  # one last look before the tree disappears

    def result(self):
        cpu_seconds = None
        if self.cpu_ticks is not None:
            try:
                cpu_seconds = self.cpu_ticks / os.sysconf("SC_CLK_TCK")
            except (OSError, ValueError):
                cpu_seconds = None
        if self.peak_pss_bytes is not None:
            peak, method = self.peak_pss_bytes, "proc-tree-pss-sum"
        elif self.peak_rss_sum_bytes is not None:
            peak, method = self.peak_rss_sum_bytes, "proc-tree-rss-sum"
        else:
            peak, method = None, None
        return {
            "peak_memory_bytes": peak,
            "peak_memory_method": method,
            "peak_pss_bytes": self.peak_pss_bytes,
            "peak_rss_sum_bytes": self.peak_rss_sum_bytes,
            "peak_single_rss_bytes": self.peak_single_rss_bytes,
            "memory_samples": self.samples,
            "cpu_time_s": cpu_seconds,
        }


def rusage_children_peak_bytes(before):
    """Peak RSS of waited-for direct children (delta-aware, best effort)."""
    try:
        import resource
        after = resource.getrusage(resource.RUSAGE_CHILDREN)
    except (ImportError, OSError):
        return None, None
    peak = after.ru_maxrss
    if sys.platform != "darwin":  # Linux reports KiB, macOS bytes.
        peak *= 1024
    cpu = (after.ru_utime + after.ru_stime)
    if before is not None:
        cpu -= before
    return (peak or None), cpu


def rusage_children_cpu():
    try:
        import resource
        usage = resource.getrusage(resource.RUSAGE_CHILDREN)
        return usage.ru_utime + usage.ru_stime
    except (ImportError, OSError):
        return None


def kill_process_group(proc):
    if proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except (ProcessLookupError, PermissionError, OSError):
        proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except (ProcessLookupError, PermissionError, OSError):
            proc.kill()
        proc.wait(timeout=5)


class LineReader(threading.Thread):
    """Drain a pipe into a queue (stdout) and/or a bounded tail (stderr)."""

    def __init__(self, stream, line_queue=None, tail=None):
        super().__init__(daemon=True, name="line-reader")
        self.stream = stream
        self.line_queue = line_queue
        self.tail = tail

    def run(self):
        try:
            for line in self.stream:
                line = line.rstrip("\n")
                if self.tail is not None:
                    self.tail.append(line)
                if self.line_queue is not None:
                    self.line_queue.put(line)
        except (OSError, ValueError):
            pass
        finally:
            if self.line_queue is not None:
                self.line_queue.put(None)  # EOF sentinel


def probe_output(path, ffprobe_bin):
    """ffprobe metadata for a rendered file; None when unavailable."""
    if not ffprobe_bin or not path.is_file():
        return None
    cmd = [ffprobe_bin, "-v", "error", "-select_streams", "v:0",
           "-show_entries", "stream=codec_name,width,height,nb_frames,avg_frame_rate",
           "-show_entries", "format=duration,size",
           "-of", "json", str(path)]
    try:
        done = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        raw = json.loads(done.stdout)
    except (OSError, ValueError, subprocess.TimeoutExpired):
        return None
    stream = (raw.get("streams") or [{}])[0]
    fmt = raw.get("format") or {}

    def _num(value, cast):
        try:
            return cast(value)
        except (TypeError, ValueError):
            return None
    return {
        "codec": stream.get("codec_name"),
        "width": stream.get("width"),
        "height": stream.get("height"),
        "nb_frames": _num(stream.get("nb_frames"), int),
        "avg_frame_rate": stream.get("avg_frame_rate"),
        "duration_s": _num(fmt.get("duration"), float),
        "size_bytes": _num(fmt.get("size"), int),
    }


# --------------------------------------------------------------------------
# MCP backend
# --------------------------------------------------------------------------

class McpError(RuntimeError):
    pass


class McpClient:
    """Minimal newline-delimited JSON-RPC 2.0 client for `kdenlive --mcp`."""

    def __init__(self, proc, stdout_queue):
        self.proc = proc
        self.queue = stdout_queue
        self.next_id = 1
        self.server_info = None

    def _send(self, message):
        line = json.dumps(message) + "\n"
        try:
            self.proc.stdin.write(line)
            self.proc.stdin.flush()
        except (OSError, ValueError) as exc:
            raise McpError(f"could not write to MCP server stdin: {exc}") from exc

    def _read_until(self, want_id, deadline):
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise McpError("timed out waiting for MCP response")
            try:
                line = self.queue.get(timeout=remaining)
            except queue.Empty:
                raise McpError("timed out waiting for MCP response") from None
            if line is None:
                raise McpError("MCP server closed stdout (crashed or exited)")
            line = line.strip()
            if not line:
                continue
            try:
                message = json.loads(line)
            except ValueError:
                raise McpError(f"non-JSON line on MCP stdout: {line[:200]!r}") from None
            if "method" in message and "id" in message:
                # Server -> client request. We never trigger confirmation
                # (overwrite=false); decline elicitation, refuse the rest.
                if message["method"] == "elicitation/create":
                    self._send({"jsonrpc": "2.0", "id": message["id"],
                                "result": {"action": "decline"}})
                else:
                    self._send({"jsonrpc": "2.0", "id": message["id"],
                                "error": {"code": -32601,
                                          "message": "benchmark client: unsupported"}})
                continue
            if "method" in message:
                continue  # notification: progress etc., not needed here
            if message.get("id") == want_id:
                return message
            # Stale/unknown response id: ignore and keep waiting.

    def request(self, method, params, timeout):
        request_id = self.next_id
        self.next_id += 1
        self._send({"jsonrpc": "2.0", "id": request_id,
                    "method": method, "params": params})
        message = self._read_until(request_id, time.monotonic() + timeout)
        if "error" in message:
            raise McpError(f"{method} failed: {json.dumps(message['error'])[:500]}")
        return message.get("result") or {}

    def notify(self, method, params=None):
        self._send({"jsonrpc": "2.0", "method": method, "params": params or {}})

    def initialize(self, timeout):
        result = self.request("initialize", {
            "protocolVersion": PROTOCOL_VERSION,
            "capabilities": {},
            "clientInfo": {"name": "mcplive-render-benchmark", "version": "1.0.0"},
        }, timeout)
        self.server_info = result.get("serverInfo")
        self.notify("notifications/initialized")
        return result

    def call_tool(self, name, arguments, timeout):
        result = self.request("tools/call",
                              {"name": name, "arguments": arguments}, timeout)
        structured = result.get("structuredContent")
        if structured is None:  # fall back to a JSON text content block
            for block in result.get("content") or []:
                if block.get("type") == "text":
                    try:
                        structured = json.loads(block.get("text") or "")
                        break
                    except ValueError:
                        structured = {"text": block.get("text")}
        if result.get("isError"):
            detail = ""
            if isinstance(structured, dict):
                detail = structured.get("error") or structured.get("message") or ""
            raise McpError(f"tool {name} {arguments.get('action', '')} "
                           f"returned an error: {detail or structured}")
        return structured or {}


def mcp_environment(project, output_dir):
    env = dict(os.environ)
    env.setdefault("QT_QPA_PLATFORM", "offscreen")
    roots = [str(project.parent), str(output_dir)]
    existing = env.get("MCPLIVE_MCP_ROOTS", "")
    if existing:
        roots = existing.split(os.pathsep) + roots
    env["MCPLIVE_MCP_ROOTS"] = os.pathsep.join(dict.fromkeys(roots))
    return env


def run_mcp_once(args, project, output_path):
    """One repetition: fresh server, render start, poll to completion."""
    cmd = [args.kdenlive_bin, "--mcp", str(project)]
    run = {"command": cmd, "backend": "mcp"}
    stdout_queue = queue.Queue()
    stderr_tail = deque(maxlen=200)
    cpu_before = rusage_children_cpu()
    spawn_at = time.monotonic()
    proc = subprocess.Popen(
        cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, text=True, bufsize=1,
        env=mcp_environment(project, output_path.parent),
        start_new_session=True)
    LineReader(proc.stdout, line_queue=stdout_queue).start()
    LineReader(proc.stderr, tail=stderr_tail).start()
    sampler = TreeSampler(proc.pid, args.sample_interval)
    sampler.start()
    client = McpClient(proc, stdout_queue)
    try:
        client.initialize(timeout=args.timeout)
        run["startup_s"] = time.monotonic() - spawn_at
        run["server_info"] = client.server_info

        render_args = {"action": "start", "output_path": str(output_path),
                       "overwrite": False}
        if args.preset:
            render_args["preset"] = args.preset
        else:
            render_args["format"] = args.format
        if args.param:
            render_args["params"] = dict(args.param)
        if args.from_frame is not None:
            render_args["from_frame"] = args.from_frame
        if args.to_frame is not None:
            render_args["to_frame"] = args.to_frame

        render_start = time.monotonic()
        started = client.call_tool("render", render_args, timeout=args.timeout)
        job_id = started.get("job_id")
        if not job_id:
            raise McpError(f"render start returned no job_id: {started}")
        run["job_id"] = job_id
        run["total_frames_reported"] = started.get("total_frames")
        run["preset_reported"] = started.get("preset")

        deadline = render_start + args.timeout
        status = {}
        while True:
            status = client.call_tool(
                "render", {"action": "status", "job_id": job_id},
                timeout=max(1.0, deadline - time.monotonic()))
            state = status.get("state")
            if state in ("completed", "failed", "cancelled"):
                break
            if time.monotonic() >= deadline:
                try:
                    client.call_tool("render",
                                     {"action": "cancel", "job_id": job_id},
                                     timeout=10)
                except McpError:
                    pass
                raise McpError(
                    f"render timed out after {args.timeout:g}s "
                    f"(last state={state!r}, progress={status.get('progress')}); "
                    "raise --timeout if this project legitimately renders longer")
            time.sleep(args.poll_interval)
        run["wall_s"] = time.monotonic() - render_start
        run["render_state"] = status.get("state")
        run["total_frames_reported"] = (
            status.get("total_frames") or run["total_frames_reported"])
        run["validation"] = status.get("validation")
        run["server_started_at"] = status.get("started_at")
        run["server_finished_at"] = status.get("finished_at")
        if status.get("state") != "completed":
            raise McpError(f"render job ended in state "
                           f"{status.get('state')!r}: {status.get('error') or status}")
        run["ok"] = True
    except McpError as exc:
        run["ok"] = False
        run["error"] = str(exc)
        if "wall_s" not in run and "startup_s" in run:
            run["wall_s"] = None
    finally:
        sampler.stop()
        run.update(sampler.result())
        # Closing stdin is the documented stdio shutdown; escalate if needed.
        try:
            if proc.stdin:
                proc.stdin.close()
        except OSError:
            pass
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            kill_process_group(proc)
        run["exit_code"] = proc.returncode
        peak, cpu = rusage_children_peak_bytes(cpu_before)
        run["rusage_child_peak_bytes"] = peak
        if run.get("cpu_time_s") is None:
            run["cpu_time_s"] = cpu
        if not run.get("ok") and stderr_tail:
            run["stderr_tail"] = list(stderr_tail)[-20:]
    return run


# --------------------------------------------------------------------------
# melt backend
# --------------------------------------------------------------------------

def melt_command(args, project, output_path):
    params = dict(FORMAT_PARAMS[args.format])
    params.update(dict(args.param))
    cmd = [args.melt_bin, str(project)]
    if args.from_frame is not None:
        cmd.append(f"in={args.from_frame}")
    if args.to_frame is not None:
        cmd.append(f"out={args.to_frame}")
    cmd += ["-consumer", "avformat", f"target={output_path}"]
    cmd += [f"{key}={value}" for key, value in params.items()]
    cmd += list(args.melt_arg)
    return cmd


def run_melt_once(args, project, output_path):
    cmd = melt_command(args, project, output_path)
    run = {"command": cmd, "backend": "melt", "startup_s": None,
           "total_frames_reported": None}
    stderr_tail = deque(maxlen=200)
    cpu_before = rusage_children_cpu()
    start = time.monotonic()
    proc = subprocess.Popen(
        cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, text=True, bufsize=1,
        start_new_session=True)
    LineReader(proc.stdout, tail=stderr_tail).start()
    sampler = TreeSampler(proc.pid, args.sample_interval)
    sampler.start()
    try:
        proc.wait(timeout=args.timeout)
        run["wall_s"] = time.monotonic() - start
        run["exit_code"] = proc.returncode
        run["ok"] = proc.returncode == 0 and output_path.is_file()
        if not run["ok"]:
            run["error"] = (f"melt exited with code {proc.returncode}"
                            + ("" if output_path.is_file()
                               else " and produced no output file"))
    except subprocess.TimeoutExpired:
        kill_process_group(proc)
        run["wall_s"] = time.monotonic() - start
        run["exit_code"] = proc.returncode
        run["ok"] = False
        run["error"] = (f"melt timed out after {args.timeout:g}s; "
                        "raise --timeout if this project legitimately "
                        "renders longer")
    finally:
        sampler.stop()
        run.update(sampler.result())
        peak, cpu = rusage_children_peak_bytes(cpu_before)
        run["rusage_child_peak_bytes"] = peak
        if run.get("cpu_time_s") is None:
            run["cpu_time_s"] = cpu
        if run.get("peak_memory_bytes") is None and peak is not None:
            run["peak_memory_bytes"] = peak
            run["peak_memory_method"] = "rusage-child-maxrss"
        if not run.get("ok") and stderr_tail:
            run["stderr_tail"] = list(stderr_tail)[-20:]
    return run


# --------------------------------------------------------------------------
# Aggregation + human summary
# --------------------------------------------------------------------------

def aggregate(values):
    clean = [value for value in values if value is not None]
    if not clean:
        return None
    return {
        "n": len(clean),
        "min": min(clean),
        "median": statistics.median(clean),
        "mean": statistics.fmean(clean),
        "max": max(clean),
        "stdev": statistics.pstdev(clean) if len(clean) > 1 else 0.0,
    }


def finalize_run(run, args, meta, output_path, ffprobe_bin):
    """Attach output size/probe and derived fps figures to one run."""
    run["output_path"] = str(output_path)
    run["output_size_bytes"] = (output_path.stat().st_size
                                if output_path.is_file() else None)
    run["probe"] = (probe_output(output_path, ffprobe_bin)
                    if args.probe else None)
    frames, source = None, None
    if args.frames is not None:
        frames, source = args.frames, "--frames"
    elif run.get("total_frames_reported"):
        frames, source = run["total_frames_reported"], "render job total_frames"
    elif run["probe"] and run["probe"].get("nb_frames"):
        frames, source = run["probe"]["nb_frames"], "ffprobe nb_frames"
    elif meta.get("estimated_frames"):
        frames, source = meta["estimated_frames"], "project XML estimate"
    if (args.from_frame is not None or args.to_frame is not None) \
            and source == "project XML estimate":
        frames, source = None, None  # estimate covers the full timeline only
    run["frames"] = frames
    run["frames_source"] = source
    profile_fps = (meta.get("profile") or {}).get("fps") or args.fps
    run["profile_fps"] = profile_fps
    wall = run.get("wall_s")
    run["effective_fps"] = (frames / wall) if frames and wall else None
    run["realtime_factor"] = (run["effective_fps"] / profile_fps
                              if run["effective_fps"] and profile_fps else None)
    if run.get("ok") and not output_path.is_file():
        run["ok"] = False
        run["error"] = "render reported success but the output file is missing"
    return run


def summarize(runs):
    ok_runs = [run for run in runs if run.get("ok")]
    return {
        "repetitions": len(runs),
        "succeeded": len(ok_runs),
        "failed": len(runs) - len(ok_runs),
        "wall_s": aggregate([run.get("wall_s") for run in ok_runs]),
        "startup_s": aggregate([run.get("startup_s") for run in ok_runs]),
        "effective_fps": aggregate([run.get("effective_fps") for run in ok_runs]),
        "realtime_factor": aggregate([run.get("realtime_factor") for run in ok_runs]),
        "peak_memory_bytes": aggregate(
            [run.get("peak_memory_bytes") for run in ok_runs]),
        "cpu_time_s": aggregate([run.get("cpu_time_s") for run in ok_runs]),
        "output_size_bytes": aggregate(
            [run.get("output_size_bytes") for run in ok_runs]),
    }


def _fmt_bytes(value):
    if value is None:
        return "n/a"
    for unit in ("B", "KiB", "MiB", "GiB"):
        if abs(value) < 1024 or unit == "GiB":
            return f"{value:.1f} {unit}" if unit != "B" else f"{value:.0f} B"
        value /= 1024


def _fmt_stat(stat, fmt="{:.2f}", unit=""):
    if not stat:
        return "n/a"
    return (f"median {fmt.format(stat['median'])}{unit}  "
            f"min {fmt.format(stat['min'])}{unit}  "
            f"max {fmt.format(stat['max'])}{unit}  (n={stat['n']})")


def human_summary(report):
    lines = []
    bench = report["benchmark"]
    meta = report["project"]
    profile = meta.get("profile") or {}
    lines.append(
        f"Render benchmark ({bench['backend']}) — {meta['path']}")
    if profile:
        lines.append(
            f"  profile: {profile.get('width')}x{profile.get('height')} "
            f"@ {profile.get('fps')} fps"
            + (f", ~{meta['estimated_frames']} frames (estimate)"
               if meta.get("estimated_frames") else ""))
    if bench.get("label"):
        lines.append(f"  label: {bench['label']}")
    for run in report["runs"]:
        tag = "warmup" if run.get("warmup") else f"run {run['index']}"
        if run.get("ok"):
            lines.append(
                f"  {tag}: {run['wall_s']:.2f}s"
                + (f", {run['effective_fps']:.1f} fps effective"
                   if run.get("effective_fps") else "")
                + (f" ({run['realtime_factor']:.2f}x realtime)"
                   if run.get("realtime_factor") else "")
                + f", peak {_fmt_bytes(run.get('peak_memory_bytes'))}"
                + (f", startup {run['startup_s']:.2f}s"
                   if run.get("startup_s") is not None else ""))
        else:
            lines.append(f"  {tag}: FAILED — {run.get('error')}")
    summary = report["summary"]
    lines.append(
        f"  wall time:      {_fmt_stat(summary['wall_s'], unit='s')}")
    lines.append(
        f"  effective fps:  {_fmt_stat(summary['effective_fps'], fmt='{:.1f}')}")
    lines.append(
        f"  realtime:       {_fmt_stat(summary['realtime_factor'], unit='x')}")
    peak = summary["peak_memory_bytes"]
    lines.append(
        "  peak memory:    " + (
            f"median {_fmt_bytes(peak['median'])}  "
            f"min {_fmt_bytes(peak['min'])}  max {_fmt_bytes(peak['max'])}"
            if peak else "n/a"))
    lines.append(
        f"  cpu time:       {_fmt_stat(summary['cpu_time_s'], unit='s')}")
    if summary["startup_s"]:
        lines.append(
            f"  server startup: {_fmt_stat(summary['startup_s'], unit='s')}"
            "  (excluded from wall time)")
    lines.append(
        f"  repetitions: {summary['succeeded']}/{summary['repetitions']} ok"
        + (f", {report['benchmark']['warmup']} warmup excluded"
           if report["benchmark"]["warmup"] else ""))
    return "\n".join(lines)


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------

def parse_param(text):
    if "=" not in text:
        raise argparse.ArgumentTypeError(
            f"expected KEY=VALUE, got {text!r} (e.g. --param crf=18)")
    key, value = text.split("=", 1)
    if not key:
        raise argparse.ArgumentTypeError(f"empty key in --param {text!r}")
    return key, value


def build_parser():
    parser = argparse.ArgumentParser(
        prog="benchmark.py",
        description="Render benchmark for mcplive (Phase 16): render a "
                    "reference project N times via kdenlive --mcp or melt "
                    "and report time / effective fps / peak memory "
                    "(median/min) as a human summary + versioned JSON.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter)
    parser.add_argument("--project", type=Path, default=DEFAULT_PROJECT,
                        help="project to render (.kdenlive)")
    backend = parser.add_mutually_exclusive_group()
    backend.add_argument("--backend", choices=("mcp", "melt"), default="mcp",
                         help="render backend")
    backend.add_argument("--mcp", dest="backend", action="store_const",
                         const="mcp", help="shortcut for --backend mcp")
    backend.add_argument("--melt", dest="backend", action="store_const",
                         const="melt", help="shortcut for --backend melt")
    parser.add_argument("--kdenlive-bin", default="kdenlive",
                        help="kdenlive binary for the MCP backend "
                             "(name on PATH or path, e.g. build/bin/kdenlive)")
    parser.add_argument("--melt-bin", default="melt",
                        help="melt binary for the melt backend")
    parser.add_argument("-n", "--repetitions", type=int, default=5,
                        help="measured repetitions")
    parser.add_argument("--warmup", type=int, default=1,
                        help="warmup repetitions, rendered but excluded "
                             "from the statistics (0 to disable)")
    parser.add_argument("--preset", default=None,
                        help="MCP render preset name, replacing --format "
                             "(--param overrides still apply; list names "
                             "via render action 'presets')")
    parser.add_argument("--format", choices=sorted(FORMAT_PARAMS),
                        default="mp4",
                        help="built-in encoder format when no --preset")
    parser.add_argument("--param", action="append", type=parse_param,
                        default=[], metavar="KEY=VALUE",
                        help="encoder param override, repeatable "
                             "(e.g. --param crf=18 --param threads=4)")
    parser.add_argument("--melt-arg", action="append", default=[],
                        metavar="ARG",
                        help="extra argument appended to the melt command, "
                             "repeatable (melt backend only)")
    parser.add_argument("--from-frame", type=int, default=None,
                        help="first frame to render (default: timeline start)")
    parser.add_argument("--to-frame", type=int, default=None,
                        help="last frame to render, inclusive "
                             "(default: timeline end)")
    parser.add_argument("--frames", type=int, default=None,
                        help="override rendered frame count for the fps "
                             "calculation (default: job total_frames, "
                             "ffprobe, then project XML estimate)")
    parser.add_argument("--fps", type=float, default=None,
                        help="override profile fps for the realtime factor")
    parser.add_argument("--output-dir", type=Path, default=None,
                        help="directory for rendered outputs "
                             "(default: a fresh temp directory)")
    parser.add_argument("--keep-outputs", action="store_true",
                        help="keep rendered files (default: delete each "
                             "after measuring; with a temp output dir the "
                             "whole directory is removed)")
    parser.add_argument("--timeout", type=float, default=600.0,
                        help="per-repetition render timeout, seconds")
    parser.add_argument("--poll-interval", type=float, default=0.1,
                        help="MCP render status poll interval, seconds "
                             "(also the wall-time resolution)")
    parser.add_argument("--sample-interval", type=float, default=0.1,
                        help="process-tree memory sampling interval, seconds")
    parser.add_argument("--probe", action=argparse.BooleanOptionalAction,
                        default=True,
                        help="probe outputs with ffprobe when available")
    parser.add_argument("--ffprobe-bin", default="ffprobe",
                        help="ffprobe binary")
    parser.add_argument("--label", default=None,
                        help="free-form label recorded in the JSON "
                             "(e.g. release name or git SHA)")
    parser.add_argument("--json-out", type=Path, default=None, metavar="PATH",
                        help="write the versioned JSON report to PATH")
    parser.add_argument("--json", action="store_true",
                        help="print the JSON report to stdout "
                             "(human summary then goes to stderr)")
    parser.add_argument("--allow-failures", action="store_true",
                        help="exit 0 even if some repetitions failed")
    parser.add_argument("--dry-run", action="store_true",
                        help="print the plan (commands, repetitions, "
                             "outputs) and exit without rendering; "
                             "missing project/binary become warnings")
    return parser


def validate(args, project, warnings):
    """Return a list of fatal configuration errors (empty == runnable)."""
    errors = []
    if args.repetitions < 1:
        errors.append("--repetitions must be >= 1")
    if args.warmup < 0:
        errors.append("--warmup must be >= 0")
    if args.timeout <= 0 or args.poll_interval <= 0 or args.sample_interval <= 0:
        errors.append("--timeout/--poll-interval/--sample-interval must be > 0")
    if args.from_frame is not None and args.from_frame < 0:
        errors.append("--from-frame must be >= 0")
    if (args.from_frame is not None and args.to_frame is not None
            and args.to_frame < args.from_frame):
        errors.append("--to-frame must be >= --from-frame")
    if args.backend == "melt" and args.preset:
        errors.append("--preset only exists on the MCP backend; for melt "
                      "use --format/--param/--melt-arg")
    if args.backend == "mcp" and args.melt_arg:
        errors.append("--melt-arg only applies to the melt backend")

    def check(condition, message):
        if not condition:
            (warnings if args.dry_run else errors).append(message)

    check(project.is_file(),
          f"project not found: {project} — pass --project PATH "
          f"(default is {DEFAULT_PROJECT.name} next to this script)")
    binary = args.kdenlive_bin if args.backend == "mcp" else args.melt_bin
    flag = "--kdenlive-bin" if args.backend == "mcp" else "--melt-bin"
    check(shutil.which(binary) is not None or Path(binary).is_file(),
          f"{args.backend} binary not found: {binary!r} — pass {flag} PATH "
          "to a build-tree or installed binary")
    return errors


def planned_output(output_dir, args, warmup, index):
    stem = f"{'warmup' if warmup else 'run'}-{index:02d}"
    extension = "mp4" if args.preset else args.format
    return output_dir / f"{stem}.{extension}"


def build_report(args, project, meta, runs, dry_run, warnings):
    measured = [run for run in runs if not run.get("warmup")]
    return {
        "schema": SCHEMA,
        "schema_version": SCHEMA_VERSION,
        "generated_at": datetime.now(timezone.utc).isoformat(),
        "dry_run": dry_run,
        "warnings": warnings,
        "benchmark": {
            "backend": args.backend,
            "binary": (args.kdenlive_bin if args.backend == "mcp"
                       else args.melt_bin),
            "repetitions": args.repetitions,
            "warmup": args.warmup,
            "preset": args.preset,
            "format": None if args.preset else args.format,
            "params": dict(args.param),
            "from_frame": args.from_frame,
            "to_frame": args.to_frame,
            "timeout_s": args.timeout,
            "poll_interval_s": args.poll_interval,
            "sample_interval_s": args.sample_interval,
            "label": args.label or os.environ.get("GITHUB_SHA"),
        },
        "project": meta,
        "environment": environment_metadata(),
        "runs": runs,
        "summary": summarize(measured),
    }


def emit(report, args, summary=None):
    text = json.dumps(report, indent=2) + "\n"
    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(text)
    if summary is None:
        summary = human_summary(report)
    if args.json:
        # stdout carries pure JSON; everything human goes to stderr.
        print(summary, file=sys.stderr)
        sys.stdout.write(text)
    else:
        print(summary)
        if args.json_out:
            print(f"  JSON report: {args.json_out}")


def main(argv=None):
    args = build_parser().parse_args(argv)
    project = args.project.expanduser()
    if not project.is_absolute():
        project = (Path.cwd() / project)
    project = Path(os.path.normpath(project))
    meta = project_metadata(project)

    warnings = []
    errors = validate(args, project, warnings)
    if errors:
        for error in errors:
            print(f"benchmark.py: error: {error}", file=sys.stderr)
        return 2

    own_temp_dir = args.output_dir is None
    if own_temp_dir and args.dry_run:
        # Show a representative path without creating anything.
        output_dir = Path(tempfile.gettempdir()) / "mcplive-render-benchmark-XXXXXX"
    elif own_temp_dir:
        output_dir = Path(tempfile.mkdtemp(prefix="mcplive-render-benchmark-"))
    else:
        output_dir = args.output_dir.expanduser().resolve()

    plan = [(True, i + 1) for i in range(args.warmup)] + \
           [(False, i + 1) for i in range(args.repetitions)]

    if args.dry_run:
        runs = []
        for warmup, index in plan:
            output_path = planned_output(output_dir, args, warmup, index)
            command = ([args.kdenlive_bin, "--mcp", str(project)]
                       if args.backend == "mcp"
                       else melt_command(args, project, output_path))
            runs.append({"index": index, "warmup": warmup, "ok": None,
                         "backend": args.backend, "command": command,
                         "output_path": str(output_path)})
        report = build_report(args, project, meta, runs,
                              dry_run=True, warnings=warnings)
        for warning in warnings:
            print(f"benchmark.py: warning: {warning}", file=sys.stderr)
        plan_lines = [f"Dry run — nothing rendered. Backend: {args.backend}, "
                      f"project: {project}"]
        for run in runs:
            tag = "warmup" if run["warmup"] else f"run {run['index']}"
            plan_lines.append(f"  {tag}: {' '.join(run['command'])}"
                              f"  ->  {run['output_path']}")
        if args.backend == "mcp":
            plan_lines.append(
                "  (per run: initialize, render start "
                f"format={args.format if not args.preset else 'preset:' + args.preset}, "
                f"poll status every {args.poll_interval}s, "
                f"timeout {args.timeout:g}s)")
        if args.json or args.json_out:
            emit(report, args, summary="\n".join(plan_lines))
        else:
            print("\n".join(plan_lines))
        return 0

    output_dir.mkdir(parents=True, exist_ok=True)
    ffprobe_bin = shutil.which(args.ffprobe_bin) if args.probe else None
    runs = []
    try:
        for warmup, index in plan:
            output_path = planned_output(output_dir, args, warmup, index)
            if output_path.exists():
                # Unique per index, but a reused --output-dir may hold a
                # previous benchmark's file; MCP overwrite=false would
                # (rightly) refuse. Remove only our own planned name.
                output_path.unlink()
            print(f"{'warmup' if warmup else f'run {index}/{args.repetitions}'}: "
                  f"rendering via {args.backend} ...",
                  file=sys.stderr, flush=True)
            if args.backend == "mcp":
                run = run_mcp_once(args, project, output_path)
            else:
                run = run_melt_once(args, project, output_path)
            run["index"] = index
            run["warmup"] = warmup
            finalize_run(run, args, meta, output_path, ffprobe_bin)
            runs.append(run)
            if not args.keep_outputs and output_path.is_file():
                output_path.unlink()
    finally:
        if own_temp_dir and not args.keep_outputs:
            shutil.rmtree(output_dir, ignore_errors=True)

    report = build_report(args, project, meta, runs,
                          dry_run=False, warnings=warnings)
    emit(report, args)
    if args.keep_outputs:
        print(f"  outputs kept in: {output_dir}", file=sys.stderr)
    failed = report["summary"]["failed"]
    if failed and not args.allow_failures:
        print(f"benchmark.py: {failed} repetition(s) failed; "
              "see the report above (stderr tails are in the JSON)",
              file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
