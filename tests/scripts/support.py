# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Shared helpers for the Phase 18 editor-script tests.

Contract under test (see README.md): a ready-made script is described by a
JSON manifest (manifest.schema.json) and its entrypoint, run as

    python3 <entrypoint> --input <media-or-json> --output <result.json> \
        --params '<json object>'

writes a JSON object to --output (or stdout) and exits 0. On failure it
exits non-zero with a Python traceback on stderr; the host (editor/MCP)
must surface that traceback, never crash. ``run_script`` models that host
boundary: it never raises for script errors, it returns a structured
result instead.

Everything here is stdlib-only. ``jsonschema`` is used when available for
full schema validation; a small fallback covers the checks the tests rely
on so the suite still runs on a bare Python install (the fallback path is
reported, not silently treated as equivalent).
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
FIXTURES = HERE / "fixtures"
REFERENCE_SCRIPTS = FIXTURES / "reference_scripts"
VALID_MANIFESTS = FIXTURES / "manifests" / "valid"
DEFAULT_SCHEMA = HERE / "manifest.schema.json"

FFMPEG = shutil.which("ffmpeg")
FFPROBE = shutil.which("ffprobe")


def schema_path() -> Path:
    """Schema to validate against; MCPLIVE_SCRIPT_SCHEMA overrides the fixture."""
    override = os.environ.get("MCPLIVE_SCRIPT_SCHEMA")
    return Path(override) if override else DEFAULT_SCHEMA


# --------------------------------------------------------------------------
# Manifest validation
# --------------------------------------------------------------------------

def load_json(path: Path):
    with open(path, encoding="utf-8") as fh:
        return json.load(fh)


def schema_errors(manifest: dict, schema: dict) -> list[str]:
    """JSON-Schema validation. Uses jsonschema when present."""
    try:
        import jsonschema
    except ImportError:
        return _fallback_schema_errors(manifest, schema)
    validator_cls = jsonschema.validators.validator_for(schema)
    validator_cls.check_schema(schema)
    validator = validator_cls(schema)
    errors = []
    for err in sorted(validator.iter_errors(manifest), key=lambda e: list(e.path)):
        where = ".".join(str(p) for p in err.absolute_path) or "<root>"
        errors.append(f"{where}: {err.message}")
    return errors


def _fallback_schema_errors(manifest: dict, schema: dict) -> list[str]:
    """Minimal stand-in when jsonschema is missing: required keys, id/version
    patterns, entrypoint shape, parameter required keys and type enum.
    Deliberately narrower than the real schema; callers can check
    ``have_jsonschema()`` to know which path ran."""
    errors: list[str] = []
    if not isinstance(manifest, dict):
        return ["<root>: manifest is not a JSON object"]
    for key in schema.get("required", []):
        if key not in manifest:
            errors.append(f"<root>: '{key}' is a required property")
    props = schema.get("properties", {})
    for key in manifest:
        if key not in props:
            errors.append(f"<root>: additional property '{key}'")
    for key in ("id", "version", "entrypoint"):
        pattern = props.get(key, {}).get("pattern")
        value = manifest.get(key)
        if pattern and isinstance(value, str) and not re.search(pattern, value):
            errors.append(f"{key}: {value!r} does not match {pattern!r}")
    param_types = (
        schema.get("$defs", {}).get("parameter", {}).get("properties", {})
        .get("type", {}).get("enum", [])
    )
    for i, param in enumerate(manifest.get("parameters") or []):
        if not isinstance(param, dict):
            errors.append(f"parameters.{i}: not an object")
            continue
        for key in ("name", "type", "description", "default"):
            if key not in param:
                errors.append(f"parameters.{i}: '{key}' is a required property")
        if param.get("type") not in param_types:
            errors.append(f"parameters.{i}.type: {param.get('type')!r} not in {param_types}")
        if param.get("type") == "enum" and not param.get("choices"):
            errors.append(f"parameters.{i}: enum parameter without choices")
    return errors


def have_jsonschema() -> bool:
    try:
        import jsonschema  # noqa: F401
    except ImportError:
        return False
    return True


_TYPE_CHECKS = {
    "number": lambda v: isinstance(v, (int, float)) and not isinstance(v, bool),
    "integer": lambda v: isinstance(v, int) and not isinstance(v, bool),
    "boolean": lambda v: isinstance(v, bool),
    "string": lambda v: isinstance(v, str),
    "enum": lambda v: isinstance(v, str),
}


def semantic_errors(manifest: dict, base_dir: Path | None = None) -> list[str]:
    """Checks JSON Schema cannot express: default inside [min, max] and of
    the declared type, enum default among choices, min <= max, duplicate
    parameter names, example parameters referencing real parameters with
    in-range values, and (when base_dir is given) the entrypoint existing
    inside base_dir."""
    errors: list[str] = []
    if not isinstance(manifest, dict):
        return ["<root>: manifest is not a JSON object"]
    params = manifest.get("parameters") or []
    seen: set[str] = set()
    by_name: dict[str, dict] = {}
    for param in params:
        if not isinstance(param, dict):
            continue
        name = param.get("name")
        if name in seen:
            errors.append(f"parameters: duplicate parameter name {name!r}")
        seen.add(name)
        by_name[name] = param
        ptype = param.get("type")
        default = param.get("default")
        check = _TYPE_CHECKS.get(ptype)
        if check is not None and "default" in param and not check(default):
            errors.append(
                f"parameters.{name}.default: {default!r} is not of type {ptype}")
        lo, hi = param.get("min"), param.get("max")
        if lo is not None and hi is not None and lo > hi:
            errors.append(f"parameters.{name}: min {lo} > max {hi}")
        if isinstance(default, (int, float)) and not isinstance(default, bool):
            if lo is not None and default < lo:
                errors.append(f"parameters.{name}.default: {default} < min {lo}")
            if hi is not None and default > hi:
                errors.append(f"parameters.{name}.default: {default} > max {hi}")
        if ptype == "enum" and default not in (param.get("choices") or []):
            errors.append(
                f"parameters.{name}.default: {default!r} not in choices "
                f"{param.get('choices')}")
    for i, example in enumerate(manifest.get("examples") or []):
        for key, value in (example.get("parameters") or {}).items():
            param = by_name.get(key)
            if param is None:
                errors.append(f"examples.{i}: unknown parameter {key!r}")
                continue
            lo, hi = param.get("min"), param.get("max")
            if isinstance(value, (int, float)):
                if lo is not None and value < lo:
                    errors.append(f"examples.{i}.{key}: {value} < min {lo}")
                if hi is not None and value > hi:
                    errors.append(f"examples.{i}.{key}: {value} > max {hi}")
            if param.get("type") == "enum" and value not in (param.get("choices") or []):
                errors.append(f"examples.{i}.{key}: {value!r} not in choices")
    if base_dir is not None:
        entry = manifest.get("entrypoint") or ""
        resolved = (base_dir / entry).resolve()
        if base_dir.resolve() not in resolved.parents and resolved != base_dir.resolve():
            errors.append(f"entrypoint: {entry!r} escapes the script directory")
        elif not resolved.is_file():
            errors.append(f"entrypoint: {entry!r} not found under {base_dir}")
    return errors


def validate_manifest(manifest: dict, schema: dict,
                      base_dir: Path | None = None) -> list[str]:
    return schema_errors(manifest, schema) + semantic_errors(manifest, base_dir)


def discover_manifests(root: Path) -> list[Path]:
    """Manifest files under root: manifest.json / *.manifest.json, skipping
    this test tree so fixtures never masquerade as shipped scripts."""
    found = []
    for pattern in ("manifest.json", "*.manifest.json"):
        for path in sorted(root.rglob(pattern)):
            if HERE in path.resolve().parents:
                continue
            found.append(path)
    return sorted(set(found))


# --------------------------------------------------------------------------
# Running a script the way the host must: errors come back, never raise
# --------------------------------------------------------------------------

@dataclass
class ScriptResult:
    ok: bool
    returncode: int | None
    output: dict | None = None          # parsed JSON result, when present
    stdout: str = ""
    stderr: str = ""
    traceback_text: str = ""            # stderr from "Traceback" onwards
    error_type: str = ""                # e.g. "ValueError", "Timeout", ...
    error_message: str = ""
    timed_out: bool = False
    command: list[str] = field(default_factory=list)


_EXCEPTION_LINE = re.compile(r"^([A-Za-z_][\w.]*(?:Error|Exception|Exit|Interrupt|Timeout|Warning)?):\s?(.*)$")


def _parse_traceback(stderr: str) -> tuple[str, str, str]:
    idx = stderr.rfind("Traceback (most recent call last):")
    if idx >= 0:
        tb = stderr[idx:].strip()
    elif "SyntaxError" in stderr or "IndentationError" in stderr:
        # Compile errors print a caret block with no Traceback header.
        tb = stderr.strip()
    else:
        return "", "", ""
    last = tb.splitlines()[-1].strip() if tb.splitlines() else ""
    match = _EXCEPTION_LINE.match(last)
    if match:
        return tb, match.group(1).rsplit(".", 1)[-1], match.group(2)
    if re.fullmatch(r"[A-Za-z_][\w.]*", last):
        # Bare exception line, e.g. "KeyboardInterrupt" with no message.
        return tb, last.rsplit(".", 1)[-1], ""
    return tb, "", last


def run_script(entrypoint: Path, input_path: Path | None = None,
               params: dict | None = None, timeout: float = 30.0,
               extra_args: list[str] | None = None) -> ScriptResult:
    """Run an entrypoint in a subprocess and report, never raise, on failure.

    This is the behaviour Phase 18 requires of the editor/MCP host: a user
    script that raises, has a syntax error, exits non-zero, prints garbage
    or hangs must produce a readable structured error (with traceback),
    not take the editor down.
    """
    import tempfile

    with tempfile.TemporaryDirectory(prefix="mcplive-script-test-") as tmp:
        out_path = Path(tmp) / "result.json"
        cmd = [sys.executable, str(entrypoint)]
        if input_path is not None:
            cmd += ["--input", str(input_path)]
        cmd += ["--output", str(out_path),
                "--params", json.dumps(params or {})]
        if extra_args:
            cmd += extra_args
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True,
                                  timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            stdout = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
            stderr = exc.stderr.decode() if isinstance(exc.stderr, bytes) else (exc.stderr or "")
            return ScriptResult(
                ok=False, returncode=None, stdout=stdout, stderr=stderr,
                error_type="Timeout",
                error_message=f"script did not finish within {timeout:g}s",
                timed_out=True, command=cmd)
        except OSError as exc:  # interpreter/entrypoint not launchable
            return ScriptResult(ok=False, returncode=None,
                                error_type=type(exc).__name__,
                                error_message=str(exc), command=cmd)

        output = None
        if out_path.is_file():
            try:
                output = json.loads(out_path.read_text(encoding="utf-8"))
            except (ValueError, OSError):
                output = None
        if output is None and proc.stdout.strip():
            try:
                parsed = json.loads(proc.stdout)
                if isinstance(parsed, dict):
                    output = parsed
            except ValueError:
                pass

        tb, err_type, err_msg = _parse_traceback(proc.stderr)
        if proc.returncode == 0 and output is not None:
            return ScriptResult(ok=True, returncode=0, output=output,
                                stdout=proc.stdout, stderr=proc.stderr,
                                command=cmd)
        if proc.returncode == 0 and output is None:
            err_type = err_type or "InvalidOutput"
            err_msg = err_msg or "script exited 0 but produced no JSON result"
        elif not err_type:
            err_type = "ScriptExit"
            err_msg = (proc.stderr.strip().splitlines() or
                       [f"script exited with code {proc.returncode}"])[-1]
        return ScriptResult(ok=False, returncode=proc.returncode,
                            output=output, stdout=proc.stdout,
                            stderr=proc.stderr, traceback_text=tb,
                            error_type=err_type, error_message=err_msg,
                            command=cmd)


# --------------------------------------------------------------------------
# Synthetic media (ffmpeg lavfi) — no binary fixtures in the repo
# --------------------------------------------------------------------------

def _ffmpeg(args: list[str]) -> None:
    if not FFMPEG:
        raise RuntimeError("ffmpeg not found on PATH")
    proc = subprocess.run([FFMPEG, "-hide_banner", "-loglevel", "error",
                           "-y", *args], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"ffmpeg failed ({proc.returncode}): {proc.stderr.strip()}")


def make_tone_silence_wav(path: Path, layout: list[tuple[str, float]],
                          sample_rate: int = 44100) -> Path:
    """layout: [(kind, seconds)] with kind in {tone, quiet, silence}.
    tone = 440 Hz sine at full level, quiet = same attenuated to about -48 dB peak
    (lavfi sine peaks at -18 dB, so volume=-30dB), silence = zeros."""
    inputs: list[str] = []
    filters: list[str] = []
    for i, (kind, seconds) in enumerate(layout):
        if kind == "silence":
            inputs += ["-f", "lavfi", "-i",
                       f"anullsrc=r={sample_rate}:cl=mono"]
            filters.append(f"[{i}:a]atrim=0:{seconds},asetpts=PTS-STARTPTS[a{i}]")
        elif kind in ("tone", "quiet"):
            inputs += ["-f", "lavfi", "-i",
                       f"sine=frequency=440:sample_rate={sample_rate}:duration={seconds}"]
            gain = ",volume=-30dB" if kind == "quiet" else ""
            filters.append(f"[{i}:a]asetpts=PTS-STARTPTS{gain}[a{i}]")
        else:
            raise ValueError(f"unknown layout kind {kind!r}")
    concat_inputs = "".join(f"[a{i}]" for i in range(len(layout)))
    filters.append(f"{concat_inputs}concat=n={len(layout)}:v=0:a=1[out]")
    _ffmpeg([*inputs, "-filter_complex", ";".join(filters),
             "-map", "[out]", "-c:a", "pcm_s16le", str(path)])
    return path


def make_moving_box_mp4(path: Path, seconds: float = 2.0, width: int = 320,
                        height: int = 240, fps: int = 10,
                        with_audio: bool = True) -> Path:
    """Black frame with a white 40x40 box sliding right at 50 px/s from
    x=10, y=100 (box centre x = 30 + 50*t, centre y = 120)."""
    # overlay (not drawbox): its x expression is evaluated per frame
    # with 't' available, drawbox's is not.
    args = ["-f", "lavfi", "-i",
            f"color=c=black:size={width}x{height}:rate={fps}:duration={seconds}",
            "-f", "lavfi", "-i",
            f"color=c=white:size=40x40:rate={fps}:duration={seconds}"]
    if with_audio:
        args += ["-f", "lavfi", "-i",
                 f"sine=frequency=440:sample_rate=44100:duration={seconds}"]
    args += ["-filter_complex", "[0][1]overlay=x='10+50*t':y=100[v]",
             "-map", "[v]"]
    if with_audio:
        args += ["-map", "2:a", "-c:a", "aac", "-shortest"]
    args += ["-c:v", "libx264", "-pix_fmt", "yuv420p", str(path)]
    _ffmpeg(args)
    return path


def probe(path: Path) -> dict:
    if not FFPROBE:
        raise RuntimeError("ffprobe not found on PATH")
    proc = subprocess.run(
        [FFPROBE, "-v", "error", "-show_streams", "-show_format",
         "-of", "json", str(path)], capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(f"ffprobe failed: {proc.stderr.strip()}")
    return json.loads(proc.stdout)


def media_duration(path: Path) -> float:
    return float(probe(path)["format"]["duration"])
