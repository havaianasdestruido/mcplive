"""Direct-ffmpeg backend: the no-MCP path for weak agents / no server.

Every applet must be able to do its job with nothing but ffmpeg on PATH.
Commands are argv lists (never a shell), output is captured, and failures
surface the tail of ffmpeg's stderr with exit code 5.
"""
from __future__ import annotations

import json
import math
import os
import shutil
import subprocess
from pathlib import Path

from .errors import AppletError, ExitCode


def _validate_timeout(timeout: float | None, what: str) -> float | None:
    if timeout is None:
        return None
    if isinstance(timeout, bool) or not isinstance(timeout, (int, float)) \
            or not math.isfinite(float(timeout)) or float(timeout) <= 0:
        raise AppletError("invalid_timeout",
                          f"{what} timeout must be a finite number > 0 "
                          f"seconds, got {timeout!r}", ExitCode.USAGE)
    return float(timeout)


def require_binary(name_or_path: str, what: str) -> str:
    if not isinstance(name_or_path, str) or not name_or_path.strip():
        raise AppletError(
            f"{what}_not_found", f"{what} not found: {name_or_path!r}",
            ExitCode.UNAVAILABLE,
            hint=f"install ffmpeg (provides {what}) or pass --{what} /path/to/{what}")
    found = shutil.which(name_or_path)
    if not found or Path(found).is_dir():
        raise AppletError(
            f"{what}_not_found", f"{what} not found: {name_or_path!r}",
            ExitCode.UNAVAILABLE,
            hint=f"install ffmpeg (provides {what}) or pass --{what} /path/to/{what}")
    return found


def run_ffmpeg(args: list[str], *, ffmpeg: str = "ffmpeg",
               timeout: float | None = None) -> subprocess.CompletedProcess:
    """Run ffmpeg with -hide_banner -nostdin; raise AppletError on failure."""
    if not isinstance(args, (list, tuple)) or \
            not all(isinstance(a, str) for a in args):
        raise AppletError("ffmpeg_bad_arguments",
                          "ffmpeg arguments must be a list of strings",
                          ExitCode.USAGE)
    timeout = _validate_timeout(timeout, "ffmpeg")
    exe = require_binary(ffmpeg, "ffmpeg")
    cmd = [exe, "-hide_banner", "-nostdin", *args]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired as e:
        raise AppletError("ffmpeg_timeout",
                          f"ffmpeg did not finish within {timeout:g}s",
                          ExitCode.TIMEOUT) from e
    except (OSError, ValueError) as e:
        raise AppletError("ffmpeg_spawn_failed",
                          f"could not start ffmpeg {exe!r}: {e}",
                          ExitCode.UNAVAILABLE,
                          hint="check --ffmpeg points to a runnable ffmpeg") from e
    if proc.returncode != 0:
        tail = "\n".join(proc.stderr.strip().splitlines()[-8:])
        raise AppletError("ffmpeg_failed",
                          f"ffmpeg exited {proc.returncode}:\n{tail}",
                          ExitCode.BACKEND_FAILED,
                          hint="command was: " + " ".join(cmd))
    return proc


def ffprobe_json(path: str | Path, *, ffprobe: str = "ffprobe",
                 timeout: float | None = 30.0) -> dict:
    """Full ffprobe dump (format + streams) as a dict.

    Bounded by ``timeout`` (default 30s): probing a FIFO or a hung mount
    must not block the applet forever.
    """
    timeout = _validate_timeout(timeout, "ffprobe")
    exe = require_binary(ffprobe, "ffprobe")
    try:
        proc = subprocess.run(
            [exe, "-v", "error", "-show_format", "-show_streams",
             "-of", "json", str(path)],
            capture_output=True, text=True, errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired as e:
        raise AppletError("ffprobe_timeout",
                          f"ffprobe did not finish within {timeout:g}s "
                          f"probing {path}", ExitCode.TIMEOUT) from e
    except (OSError, ValueError) as e:
        raise AppletError("ffprobe_spawn_failed",
                          f"could not start ffprobe {exe!r}: {e}",
                          ExitCode.UNAVAILABLE,
                          hint="check --ffprobe points to a runnable ffprobe") from e
    if proc.returncode != 0:
        raise AppletError("ffprobe_failed",
                          f"ffprobe could not read {path}: "
                          f"{proc.stderr.strip()[-300:]}",
                          ExitCode.INPUT,
                          hint="is the input a media file ffmpeg understands?")
    try:
        info = json.loads(proc.stdout or "{}")
    except (json.JSONDecodeError, ValueError) as e:
        raise AppletError("ffprobe_failed",
                          f"ffprobe returned invalid JSON for {path}: {e}",
                          ExitCode.BACKEND_FAILED,
                          hint="check --ffprobe points to a real ffprobe") from e
    if not isinstance(info, dict):
        raise AppletError("ffprobe_failed",
                          f"ffprobe returned {type(info).__name__} for "
                          f"{path}, expected an object",
                          ExitCode.BACKEND_FAILED)
    return info


def media_duration(path: str | Path, *, ffprobe: str = "ffprobe") -> float | None:
    info = ffprobe_json(path, ffprobe=ffprobe)
    try:
        duration = float(info["format"]["duration"])
    except (KeyError, TypeError, ValueError):
        return None
    # 'N/A' fails float() above; nan/inf/negative parse but are not durations
    # and would poison the JSON envelope.
    return duration if math.isfinite(duration) and duration >= 0 else None


def check_input_file(path: str | Path) -> Path:
    if isinstance(path, str) and not path.strip():
        raise AppletError("input_not_found", "input file path is empty",
                          ExitCode.INPUT)
    p = Path(path).expanduser()
    if not p.exists():
        raise AppletError("input_not_found", f"input file not found: {p}",
                          ExitCode.INPUT,
                          hint="check the path, or use --pick-input to choose "
                               "the file in a native dialog")
    if not p.is_file():
        raise AppletError("input_not_a_file", f"input is not a file: {p}",
                          ExitCode.INPUT)
    return p


def check_output_file(path: str | Path, *, overwrite: bool,
                      input_path: str | Path | None = None) -> Path:
    """Validate an output path before any backend runs.

    Catches, all as exit 3: output is a directory, output already exists
    (including a dangling symlink) without --overwrite, the parent is
    missing or is a file, and -- when ``input_path`` is given -- output
    being the same file as the input (ffmpeg -y would truncate the source
    before reading it, even via symlink/hardlink aliases).
    """
    if isinstance(path, str) and not path.strip():
        raise AppletError("output_invalid", "output file path is empty",
                          ExitCode.INPUT)
    p = Path(path).expanduser()
    if p.is_dir():
        raise AppletError("output_is_directory",
                          f"output is a directory: {p}", ExitCode.INPUT,
                          hint="choose a file path inside it")
    if os.path.lexists(p) and not overwrite:
        # Checked before same-as-input so the long-standing output_exists
        # code keeps winning when both apply and nothing would be lost.
        raise AppletError("output_exists", f"output already exists: {p}",
                          ExitCode.INPUT,
                          hint="pass --overwrite to replace it, or choose "
                               "another output path")
    if input_path is not None:
        src = Path(input_path).expanduser()
        try:
            same = src.exists() and os.path.lexists(p) and \
                os.path.samefile(src, p)
        except OSError:
            same = False
        if same or src.resolve() == p.resolve():
            raise AppletError("output_same_as_input",
                              f"output is the same file as the input: {p}",
                              ExitCode.INPUT,
                              hint="choose a different output path; "
                                   "overwriting the input would destroy it")
    parent = p.parent
    if parent and str(parent) not in ("", "."):
        if not parent.exists():
            raise AppletError("output_dir_missing",
                              f"output directory does not exist: {parent}",
                              ExitCode.INPUT, hint="create it first, or fix the path")
        if not parent.is_dir():
            raise AppletError("output_dir_invalid",
                              f"output parent is not a directory: {parent}",
                              ExitCode.INPUT, hint="fix the output path")
    return p
