#!/usr/bin/env python3
"""OTIO bridge manifest (Phase 29): describe a timeline exchange package
between MCPLive and FilmCraft/EffectCraft without depending on the OTIO
python package being installed. Produces/consumes a JSON manifest that
sits next to the .otio file and records media relink hints + lossy parts.

Media entries are package-relative POSIX paths only. Absolute paths,
``..`` traversal (POSIX or Windows style) and duplicates are rejected at
both creation and validation time, so a hostile or hand-edited manifest
cannot point relink outside the package. Validation raises ``ValueError``
with the offending field; it never relies on ``assert`` (stripped by -O).
"""
import json
import pathlib
import sys

LOSSY = ["effects", "keyframes-partial", "color-management"]
DIRECTIONS = ("export", "import")
RELINK = "relative-paths-first"
MAX_MEDIA = 10000
MAX_ENTRY = 1024


def _fail(msg):
    raise ValueError(f"otio bridge manifest: {msg}")


def _check_media_entry(entry):
    if not isinstance(entry, str) or not entry.strip():
        _fail(f"media entry {entry!r} must be a non-empty string")
    if entry != entry.strip() or len(entry) > MAX_ENTRY:
        _fail(f"media entry {entry!r} has surrounding whitespace or is "
              "too long")
    if any(ord(c) < 0x20 for c in entry):
        _fail(f"media entry {entry!r} contains control characters")
    if "\\" in entry:
        _fail(f"media entry {entry!r} must use POSIX '/' separators")
    if entry.startswith("/") or (len(entry) > 1 and entry[1] == ":"):
        _fail(f"media entry {entry!r} must be relative, not absolute")
    parts = entry.split("/")
    if any(part in ("", ".", "..") for part in parts):
        _fail(f"media entry {entry!r} contains an empty, '.' or '..' "
              "path component (traversal is not allowed)")
    return entry


def _check_media(media):
    if not isinstance(media, list) or not media:
        _fail("media must be a non-empty list of relative paths")
    if len(media) > MAX_MEDIA:
        _fail(f"media has more than {MAX_MEDIA} entries")
    for entry in media:
        _check_media_entry(entry)
    if len(set(media)) != len(media):
        _fail("media has duplicate entries")
    return media


def _check_timeline(name):
    if not isinstance(name, str) or not name.strip():
        _fail("timeline must be a non-empty string")
    if any(c in name for c in "/\\") or any(ord(c) < 0x20 for c in name):
        _fail("timeline must be a name, not a path")
    return name


def manifest(timeline_name, media, direction="export"):
    _check_timeline(timeline_name)
    if direction not in DIRECTIONS:
        _fail(f"direction must be one of {DIRECTIONS}")
    _check_media(media)
    return {"schema": 1, "kind": "mcplive-otio-bridge",
            "timeline": timeline_name, "direction": direction,
            "media": sorted(media), "lossy": list(LOSSY),
            "relink": RELINK}


def validate(m):
    """Strict structural validation; True or ValueError naming the field."""
    if not isinstance(m, dict):
        _fail("top level must be an object")
    if m.get("kind") != "mcplive-otio-bridge":
        _fail("kind must be 'mcplive-otio-bridge'")
    if m.get("schema") != 1 or isinstance(m.get("schema"), bool):
        _fail("schema must be 1")
    _check_timeline(m.get("timeline"))
    if m.get("direction") not in DIRECTIONS:
        _fail(f"direction must be one of {DIRECTIONS}")
    _check_media(m.get("media"))
    lossy = m.get("lossy")
    if not isinstance(lossy, list) or not all(
            isinstance(x, str) and x for x in lossy):
        _fail("lossy must be a list of non-empty strings")
    if m.get("relink") != RELINK:
        _fail(f"relink must be {RELINK!r}")
    return True


def check_relink(m, base_dir):
    """Resolve manifest media under ``base_dir`` (the package folder).

    Returns ``{"ok": [...], "missing": [...], "unsafe": [...]}`` in
    manifest order. ``unsafe`` entries resolve outside the package
    (e.g. a symlink escaping it) and must never be followed; ``missing``
    entries are broken relinks the caller should report, not hide.
    """
    validate(m)
    base = pathlib.Path(base_dir)
    if not base.is_dir():
        _fail(f"relink base {str(base_dir)!r} is not an existing directory")
    base = base.resolve()
    report = {"ok": [], "missing": [], "unsafe": []}
    for entry in m["media"]:
        target = (base / entry).resolve()
        if target != base and base not in target.parents:
            report["unsafe"].append(entry)
        elif target.is_file():
            report["ok"].append(entry)
        else:
            report["missing"].append(entry)
    return report


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print("usage: otio_bridge.py <timeline> <media> [media...]",
              file=sys.stderr)
        raise SystemExit(2)
    try:
        print(json.dumps(manifest(sys.argv[1], sys.argv[2:]), indent=2))
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1)
