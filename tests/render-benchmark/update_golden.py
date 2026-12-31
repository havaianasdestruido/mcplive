#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kdenlive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Update or verify the golden frames for the render benchmark (Phase 16).

Golden frames are the visual reference the CI compares every rendered frame
against. Replacing them therefore must be an explicit, reviewed act -- never
a side effect of a test run, and never something CI does to make itself
green. This tool enforces that:

* ``update`` requires ``--reason`` (why the reference is changing, recorded
  in the manifest and kept in its history) and ``--version`` (the
  application/render version that produced the frames).
* ``update`` refuses to overwrite an existing golden set unless
  ``--force-overwrite`` is given, and refuses to run under CI unless
  ``--allow-ci`` is given.
* Every frame must be a structurally valid PNG (signature, chunk CRCs,
  IHDR/IDAT/IEND, decompressible image data of the expected size); all
  frames must share dimensions and, when numbered, form a gapless sequence.
* A ``manifest.json`` next to the frames records the SHA-256, size and
  dimensions of every frame plus version, date (UTC) and reason, and keeps
  the previous entries as an audit history.
* ``verify`` re-checks the manifest against the files on disk: hashes,
  sizes, PNG validity, missing frames and unlisted extra frames.

Only the Python standard library is used, so the tool runs anywhere the
benchmark does.

Exit codes: 0 ok, 2 invalid input/usage, 3 overwrite refused,
4 integrity check failed.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile
import zlib
from datetime import datetime, timezone
from pathlib import Path

TOOL_NAME = "update_golden.py"
TOOL_VERSION = "1.0.0"
SCHEMA_VERSION = 1
MANIFEST_NAME = "manifest.json"
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
FRAME_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]*\.png$")
TRAILING_NUMBER_RE = re.compile(r"(\d+)\.png$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
# Reasons that explain nothing; the reviewer deserves better.
GENERIC_REASONS = {"update", "fix", "test", "golden", "refresh", "regen", "wip", "change"}
CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}  # PNG color type -> channels


class GoldenError(Exception):
    """Fatal error with a process exit code."""

    def __init__(self, message: str, exit_code: int = 2) -> None:
        super().__init__(message)
        self.exit_code = exit_code


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def inspect_png(name: str, data: bytes) -> dict:
    """Validate PNG structure and return its geometry.

    Raises GoldenError on anything that is not a complete, intact PNG --
    a renamed file, a truncated render or a corrupted chunk must never
    become the reference.
    """
    if len(data) < len(PNG_SIGNATURE) + 8 or not data.startswith(PNG_SIGNATURE):
        raise GoldenError(f"{name}: not a PNG file (bad signature)")
    offset = len(PNG_SIGNATURE)
    ihdr = None
    idat = bytearray()
    seen_iend = False
    first = True
    while offset < len(data):
        if offset + 8 > len(data):
            raise GoldenError(f"{name}: truncated chunk header at byte {offset}")
        (length,) = struct.unpack(">I", data[offset : offset + 4])
        chunk_type = data[offset + 4 : offset + 8]
        end = offset + 8 + length
        if end + 4 > len(data):
            raise GoldenError(f"{name}: truncated {chunk_type!r} chunk")
        chunk_data = data[offset + 8 : end]
        (stored_crc,) = struct.unpack(">I", data[end : end + 4])
        if zlib.crc32(chunk_type + chunk_data) & 0xFFFFFFFF != stored_crc:
            raise GoldenError(f"{name}: CRC mismatch in {chunk_type.decode('latin1')} chunk")
        if first and chunk_type != b"IHDR":
            raise GoldenError(f"{name}: first chunk is not IHDR")
        first = False
        if chunk_type == b"IHDR":
            if ihdr is not None or length != 13:
                raise GoldenError(f"{name}: duplicate or malformed IHDR")
            width, height = struct.unpack(">II", chunk_data[:8])
            bit_depth, color_type = chunk_data[8], chunk_data[9]
            compression, filter_method, interlace = chunk_data[10], chunk_data[11], chunk_data[12]
            if width == 0 or height == 0:
                raise GoldenError(f"{name}: zero dimension ({width}x{height})")
            if color_type not in CHANNELS or bit_depth not in (1, 2, 4, 8, 16):
                raise GoldenError(f"{name}: unsupported color type {color_type}/bit depth {bit_depth}")
            if compression != 0 or filter_method != 0 or interlace not in (0, 1):
                raise GoldenError(f"{name}: unsupported compression/filter/interlace")
            ihdr = {
                "width": width,
                "height": height,
                "bit_depth": bit_depth,
                "color_type": color_type,
                "interlace": interlace,
            }
        elif chunk_type == b"IDAT":
            idat += chunk_data
        elif chunk_type == b"IEND":
            seen_iend = True
            offset = end + 4
            break
        offset = end + 4
    if ihdr is None:
        raise GoldenError(f"{name}: missing IHDR")
    if not idat:
        raise GoldenError(f"{name}: missing IDAT (no image data)")
    if not seen_iend:
        raise GoldenError(f"{name}: missing IEND (truncated render?)")
    if offset != len(data):
        raise GoldenError(f"{name}: {len(data) - offset} trailing byte(s) after IEND")
    try:
        raw = zlib.decompress(bytes(idat))
    except zlib.error as exc:
        raise GoldenError(f"{name}: IDAT does not decompress: {exc}") from exc
    if not raw:
        raise GoldenError(f"{name}: IDAT decompresses to nothing")
    # For the common non-interlaced, >=8-bit case the raw size is exact:
    # one filter byte plus one scanline of pixels per row.
    if ihdr["interlace"] == 0 and ihdr["bit_depth"] >= 8:
        row = 1 + ihdr["width"] * CHANNELS[ihdr["color_type"]] * (ihdr["bit_depth"] // 8)
        expected = row * ihdr["height"]
        if len(raw) != expected:
            raise GoldenError(
                f"{name}: decompressed data is {len(raw)} bytes, expected {expected} "
                f"for {ihdr['width']}x{ihdr['height']}"
            )
    return {k: ihdr[k] for k in ("width", "height", "bit_depth", "color_type")}


def collect_frames(source: Path) -> list[dict]:
    """Read and validate every frame in *source* (non-recursive)."""
    if not source.is_dir():
        raise GoldenError(f"source is not a directory: {source}")
    frames = []
    ignored = []
    for entry in sorted(source.iterdir(), key=lambda p: p.name):
        if entry.is_symlink():
            raise GoldenError(f"{entry.name}: symlinks are not accepted as golden frames")
        if entry.is_dir():
            ignored.append(entry.name + "/")
            continue
        if not entry.name.endswith(".png"):
            ignored.append(entry.name)
            continue
        if not FRAME_NAME_RE.match(entry.name):
            raise GoldenError(
                f"{entry.name}: frame names must match {FRAME_NAME_RE.pattern} "
                "(recommended: frame_0001.png, frame_0002.png, ...)"
            )
        data = entry.read_bytes()
        if not data:
            raise GoldenError(f"{entry.name}: empty file")
        info = inspect_png(entry.name, data)
        frames.append(
            {"file": entry.name, "sha256": sha256_bytes(data), "bytes": len(data), **info, "_path": entry}
        )
    if ignored:
        print(f"note: ignoring non-frame entries in source: {', '.join(ignored)}", file=sys.stderr)
    if not frames:
        raise GoldenError(f"no .png frames found in {source}")
    sizes = {(f["width"], f["height"]) for f in frames}
    if len(sizes) > 1:
        raise GoldenError(f"frames have differing dimensions: {sorted(sizes)}")
    return frames


def check_sequence(frames: list[dict], allow_gaps: bool) -> None:
    numbers = []
    for frame in frames:
        match = TRAILING_NUMBER_RE.search(frame["file"])
        if match:
            numbers.append(int(match.group(1)))
    if len(numbers) != len(frames):
        print("warning: not all frames are numbered; sequence cannot be checked", file=sys.stderr)
        return
    if len(set(numbers)) != len(numbers):
        raise GoldenError(f"duplicate frame numbers: {sorted(numbers)}")
    expected = list(range(min(numbers), min(numbers) + len(numbers)))
    if sorted(numbers) != expected:
        missing = sorted(set(expected) - set(numbers))
        message = f"frame sequence has gaps, missing number(s): {missing}"
        if allow_gaps:
            print(f"warning: {message} (--allow-gaps given)", file=sys.stderr)
        else:
            raise GoldenError(message + " (use --allow-gaps only if this is intentional)")


def read_manifest(golden_dir: Path) -> dict | None:
    path = golden_dir / MANIFEST_NAME
    if not path.is_file():
        return None
    try:
        manifest = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise GoldenError(f"{path}: unreadable manifest: {exc}", exit_code=4) from exc
    if not isinstance(manifest, dict):
        raise GoldenError(f"{path}: manifest is not a JSON object", exit_code=4)
    return manifest


def manifest_problems(golden_dir: Path, manifest: dict) -> list[str]:
    """Return integrity problems of the golden set described by *manifest*."""
    problems: list[str] = []

    def check(condition: bool, message: str) -> None:
        if not condition:
            problems.append(message)

    check(manifest.get("schema_version") == SCHEMA_VERSION,
          f"schema_version is {manifest.get('schema_version')!r}, expected {SCHEMA_VERSION}")
    for field in ("version", "reason", "generated_at"):
        value = manifest.get(field)
        check(isinstance(value, str) and bool(value.strip()), f"manifest field {field!r} missing/empty")
    generated_at = manifest.get("generated_at")
    if isinstance(generated_at, str):
        try:
            parsed = datetime.fromisoformat(generated_at.replace("Z", "+00:00"))
            check(parsed.tzinfo is not None, "generated_at has no timezone")
        except ValueError:
            problems.append(f"generated_at is not ISO 8601: {generated_at!r}")
    history = manifest.get("history", [])
    check(isinstance(history, list), "history is not a list")
    if isinstance(history, list):
        for i, entry in enumerate(history):
            ok = isinstance(entry, dict) and all(
                isinstance(entry.get(k), str) and entry[k].strip()
                for k in ("version", "reason", "generated_at")
            )
            check(ok, f"history[{i}] lacks version/reason/generated_at")

    frames = manifest.get("frames")
    check(isinstance(frames, list) and bool(frames), "manifest has no frames list")
    if not isinstance(frames, list):
        return problems
    check(manifest.get("frame_count") == len(frames),
          f"frame_count {manifest.get('frame_count')!r} != {len(frames)} frame entries")
    names = [f.get("file") for f in frames if isinstance(f, dict)]
    check(len(names) == len(frames) and all(isinstance(n, str) for n in names),
          "some frame entries lack a file name")
    check(names == sorted(names), "frame entries are not sorted by file name")
    check(len(set(names)) == len(names), "duplicate frame entries in manifest")

    listed = set()
    dimensions = set()
    for frame in frames:
        if not isinstance(frame, dict) or not isinstance(frame.get("file"), str):
            continue
        name = frame["file"]
        listed.add(name)
        if not FRAME_NAME_RE.match(name) or Path(name).name != name:
            problems.append(f"{name}: invalid frame name in manifest")
            continue
        if not (isinstance(frame.get("sha256"), str) and SHA256_RE.match(frame["sha256"])):
            problems.append(f"{name}: sha256 missing or malformed")
        path = golden_dir / name
        if path.is_symlink() or not path.is_file():
            problems.append(f"{name}: listed in manifest but missing on disk")
            continue
        data = path.read_bytes()
        if frame.get("bytes") != len(data):
            problems.append(f"{name}: size {len(data)} != manifest {frame.get('bytes')!r}")
        if sha256_bytes(data) != frame.get("sha256"):
            problems.append(f"{name}: SHA-256 mismatch (file changed since manifest was written)")
        try:
            info = inspect_png(name, data)
        except GoldenError as exc:
            problems.append(str(exc))
            continue
        for key in ("width", "height", "bit_depth", "color_type"):
            if frame.get(key) != info[key]:
                problems.append(f"{name}: {key} {info[key]} != manifest {frame.get(key)!r}")
        dimensions.add((info["width"], info["height"]))
    if len(dimensions) > 1:
        problems.append(f"frames have differing dimensions: {sorted(dimensions)}")
    on_disk = {p.name for p in golden_dir.iterdir() if p.name.endswith(".png")}
    for extra in sorted(on_disk - listed):
        problems.append(f"{extra}: present on disk but not listed in manifest")
    return problems


def verify(golden_dir: Path) -> int:
    if not golden_dir.is_dir():
        raise GoldenError(f"golden directory does not exist: {golden_dir}", exit_code=4)
    manifest = read_manifest(golden_dir)
    if manifest is None:
        pngs = sorted(p.name for p in golden_dir.iterdir() if p.name.endswith(".png"))
        if pngs:
            raise GoldenError(
                f"{golden_dir}: {len(pngs)} frame(s) present but no {MANIFEST_NAME}; "
                "an unmanifested golden set cannot be trusted",
                exit_code=4,
            )
        print(f"{golden_dir}: no golden frames yet (empty set, nothing to verify)")
        return 0
    problems = manifest_problems(golden_dir, manifest)
    if problems:
        for problem in problems:
            print(f"FAIL: {problem}", file=sys.stderr)
        raise GoldenError(f"{len(problems)} integrity problem(s) in {golden_dir}", exit_code=4)
    frames = manifest["frames"]
    print(
        f"OK: {len(frames)} golden frame(s), {frames[0]['width']}x{frames[0]['height']}, "
        f"version {manifest['version']!r}, updated {manifest['generated_at']}"
    )
    print(f"reason: {manifest['reason']}")
    return 0


def summarize_diff(old: dict | None, frames: list[dict]) -> tuple[dict, bool]:
    old_map = {}
    if old and isinstance(old.get("frames"), list):
        old_map = {f["file"]: f.get("sha256") for f in old["frames"] if isinstance(f, dict) and "file" in f}
    new_map = {f["file"]: f["sha256"] for f in frames}
    diff = {
        "added": sorted(set(new_map) - set(old_map)),
        "removed": sorted(set(old_map) - set(new_map)),
        "changed": sorted(n for n in set(new_map) & set(old_map) if new_map[n] != old_map[n]),
        "unchanged": sorted(n for n in set(new_map) & set(old_map) if new_map[n] == old_map[n]),
    }
    return diff, old_map == new_map and bool(old_map)


def print_diff(diff: dict) -> None:
    for key in ("added", "removed", "changed", "unchanged"):
        names = diff[key]
        shown = ", ".join(names[:10]) + (f", ... (+{len(names) - 10} more)" if len(names) > 10 else "")
        print(f"  {key}: {len(names)}" + (f" ({shown})" if names else ""))


def validate_reason(reason: str) -> str:
    reason = " ".join(reason.split())
    if len(reason) < 10 or reason.lower().strip(".! ") in GENERIC_REASONS:
        raise GoldenError(
            "--reason must actually explain the change (>= 10 characters, "
            "e.g. 'brightness effect now uses linear-light math, see PR #123')"
        )
    return reason


def validate_version(version: str) -> str:
    version = version.strip()
    if not version or "\n" in version or "\r" in version:
        raise GoldenError("--version must be a non-empty single line, e.g. 'mcplive 26.08.0 (abc1234)'")
    return version


def update(args: argparse.Namespace) -> int:
    reason = validate_reason(args.reason)
    version = validate_version(args.version)
    if (os.environ.get("CI") or os.environ.get("GITHUB_ACTIONS")) and not args.allow_ci:
        raise GoldenError(
            "refusing to update golden frames under CI: updating the reference "
            "is a reviewed, local act (pass --allow-ci only for a deliberate, "
            "manually dispatched job)",
            exit_code=3,
        )
    source = args.source.resolve()
    golden_dir = args.golden_dir.resolve()
    if source == golden_dir or golden_dir in source.parents or source in golden_dir.parents:
        raise GoldenError("source and golden directory must be separate, non-nested directories")

    frames = collect_frames(source)
    if len(frames) < args.min_frames:
        raise GoldenError(f"only {len(frames)} frame(s), --min-frames is {args.min_frames}")
    if args.expected_frames is not None and len(frames) != args.expected_frames:
        raise GoldenError(f"expected {args.expected_frames} frame(s), found {len(frames)}")
    check_sequence(frames, args.allow_gaps)
    if len({f["sha256"] for f in frames}) == 1 and len(frames) > 1:
        print("warning: all frames are byte-identical; is the render actually animated?",
              file=sys.stderr)

    golden_dir.mkdir(parents=True, exist_ok=True)
    old_manifest = read_manifest(golden_dir)
    existing_pngs = sorted(p.name for p in golden_dir.iterdir() if p.name.endswith(".png"))
    diff, identical = summarize_diff(old_manifest, frames)
    print(f"golden update: {len(frames)} frame(s) "
          f"{frames[0]['width']}x{frames[0]['height']} from {source}")
    print_diff(diff)
    if identical:
        print("new frames are identical to the current golden set; nothing written")
        return 0
    if (old_manifest is not None or existing_pngs) and not args.force_overwrite:
        raise GoldenError(
            "golden set already exists; refusing to overwrite without "
            "--force-overwrite. Review the diff above first -- if the render "
            "change is intended, re-run with the flag and a --reason that "
            "explains it.",
            exit_code=3,
        )
    if args.dry_run:
        print("dry run: nothing written")
        return 0

    history = []
    previous_manifest_sha256 = None
    if old_manifest is not None:
        previous_manifest_sha256 = sha256_bytes((golden_dir / MANIFEST_NAME).read_bytes())
        if isinstance(old_manifest.get("history"), list):
            history = [e for e in old_manifest["history"] if isinstance(e, dict)]
        history.append({
            "version": old_manifest.get("version"),
            "reason": old_manifest.get("reason"),
            "generated_at": old_manifest.get("generated_at"),
            "frame_count": old_manifest.get("frame_count"),
            "manifest_sha256": previous_manifest_sha256,
        })
    manifest = {
        "schema_version": SCHEMA_VERSION,
        "tool": {"name": TOOL_NAME, "version": TOOL_VERSION},
        "version": version,
        "reason": reason,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "frame_count": len(frames),
        "width": frames[0]["width"],
        "height": frames[0]["height"],
        "previous_manifest_sha256": previous_manifest_sha256,
        "history": history,
        "frames": [
            {k: f[k] for k in ("file", "sha256", "bytes", "width", "height", "bit_depth", "color_type")}
            for f in frames
        ],
    }

    # Stage new frames and back up the old set inside the golden dir (same
    # filesystem), swap, write the manifest last, and verify before the
    # backup is dropped. Any failure rolls the old set back.
    staging = Path(tempfile.mkdtemp(prefix=".update-staging-", dir=golden_dir))
    try:
        new_dir = staging / "new"
        backup_dir = staging / "backup"
        new_dir.mkdir()
        backup_dir.mkdir()
        for frame in frames:
            shutil.copyfile(frame["_path"], new_dir / frame["file"])
            copied = (new_dir / frame["file"]).read_bytes()
            if sha256_bytes(copied) != frame["sha256"]:
                raise GoldenError(f"{frame['file']}: copy corrupted while staging", exit_code=4)
        for name in existing_pngs:
            shutil.copyfile(golden_dir / name, backup_dir / name)
        if old_manifest is not None:
            shutil.copyfile(golden_dir / MANIFEST_NAME, backup_dir / MANIFEST_NAME)
        try:
            for name in existing_pngs:
                (golden_dir / name).unlink()
            for frame in frames:
                os.replace(new_dir / frame["file"], golden_dir / frame["file"])
            manifest_tmp = staging / MANIFEST_NAME
            manifest_tmp.write_text(
                json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
                encoding="utf-8",
            )
            os.replace(manifest_tmp, golden_dir / MANIFEST_NAME)
            problems = manifest_problems(golden_dir, read_manifest(golden_dir) or {})
            if problems:
                raise GoldenError("post-write verification failed: " + "; ".join(problems),
                                  exit_code=4)
        except BaseException:
            for path in golden_dir.glob("*.png"):
                path.unlink()
            for path in backup_dir.iterdir():
                shutil.copyfile(path, golden_dir / path.name)
            if old_manifest is None and (golden_dir / MANIFEST_NAME).exists():
                (golden_dir / MANIFEST_NAME).unlink()
            raise
    finally:
        shutil.rmtree(staging, ignore_errors=True)

    print(f"golden set updated: {golden_dir / MANIFEST_NAME}")
    print(f"version: {version}")
    print(f"reason: {reason}")
    print("review the frame diff and commit frames + manifest together")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Update (explicitly, with a recorded reason) or verify "
                    "the render-benchmark golden frames.")
    sub = parser.add_subparsers(dest="command", required=True)
    default_golden = Path(__file__).resolve().parent / "golden"

    upd = sub.add_parser("update", help="replace the golden set with frames from --source")
    upd.add_argument("--source", type=Path, required=True,
                     help="directory with the freshly rendered .png frames")
    upd.add_argument("--golden-dir", type=Path, default=default_golden,
                     help=f"golden directory (default: {default_golden})")
    upd.add_argument("--reason", required=True,
                     help="why the reference is changing; recorded in the manifest")
    upd.add_argument("--version", required=True,
                     help="application/render version that produced the frames")
    upd.add_argument("--force-overwrite", "--overwrite", action="store_true",
                     help="required to replace an existing golden set")
    upd.add_argument("--dry-run", action="store_true",
                     help="validate and show the diff, write nothing")
    upd.add_argument("--expected-frames", type=int, default=None,
                     help="fail unless exactly this many frames are present")
    upd.add_argument("--min-frames", type=int, default=1,
                     help="fail if fewer frames than this (default: 1)")
    upd.add_argument("--allow-gaps", action="store_true",
                     help="allow gaps in the frame numbering (discouraged)")
    upd.add_argument("--allow-ci", action="store_true",
                     help="allow updating under CI (manual dispatch only)")

    ver = sub.add_parser("verify", help="check manifest vs frames on disk")
    ver.add_argument("--golden-dir", type=Path, default=default_golden,
                     help=f"golden directory (default: {default_golden})")

    args = parser.parse_args(argv)
    try:
        if args.command == "update":
            return update(args)
        return verify(args.golden_dir.resolve())
    except GoldenError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    sys.exit(main())
