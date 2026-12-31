#!/usr/bin/env python3
"""ArtCraft interchange format registry lookup (Phase 29).

Strict by contract: a malformed registry raises ``ValueError`` (never a
bare ``KeyError``/``assert``, which ``python3 -O`` would strip), and an
unknown extension is an explicit empty result, not a crash.
"""
import json
import os
import pathlib
import re
import sys

REG = pathlib.Path(__file__).resolve().parents[2] / "data/artcraft/formats.json"
_ID = re.compile(r"^[a-z0-9][a-z0-9-]*$")
_EXT = re.compile(r"^[a-z0-9]+$")
_DIRECTIONS = ("both", "import", "export")


def _fail(msg):
    raise ValueError(f"formats registry: {msg}")


def _nonempty_str(value, field):
    if not isinstance(value, str) or not value.strip():
        _fail(f"{field} must be a non-empty string")
    return value


def _extensions(value, field):
    if not isinstance(value, list) or not value:
        _fail(f"{field} must be a non-empty list")
    for ext in value:
        if not isinstance(ext, str) or not _EXT.match(ext):
            _fail(f"{field} entry {ext!r} is not a canonical lowercase "
                  "extension (no dot, no path separators)")
    if len(set(value)) != len(value):
        _fail(f"{field} has duplicate extensions")
    return value


def validate_registry(d):
    """Validate a parsed registry dict; return it or raise ValueError."""
    if not isinstance(d, dict):
        _fail("top level must be an object")
    if d.get("schema") != 1 or isinstance(d.get("schema"), bool):
        _fail("schema must be 1")
    apps = d.get("apps")
    if not isinstance(apps, list) or not apps:
        _fail("apps must be a non-empty list")
    seen = set()
    for app in apps:
        if not isinstance(app, dict):
            _fail("each app must be an object")
        app_id = _nonempty_str(app.get("id"), "app.id")
        if not _ID.match(app_id):
            _fail(f"app.id {app_id!r} is not a slug")
        if app_id in seen:
            _fail(f"duplicate app.id {app_id!r}")
        seen.add(app_id)
        for field in ("name", "kind", "mcplive_role"):
            _nonempty_str(app.get(field), f"app {app_id}.{field}")
        _extensions(app.get("extensions"), f"app {app_id}.extensions")
    bridges = d.get("bridges")
    if not isinstance(bridges, list) or not bridges:
        _fail("bridges must be a non-empty list")
    seen = set()
    for bridge in bridges:
        if not isinstance(bridge, dict):
            _fail("each bridge must be an object")
        bridge_id = _nonempty_str(bridge.get("id"), "bridge.id")
        if bridge_id in seen:
            _fail(f"duplicate bridge.id {bridge_id!r}")
        seen.add(bridge_id)
        _nonempty_str(bridge.get("format"), f"bridge {bridge_id}.format")
        if bridge.get("direction") not in _DIRECTIONS:
            _fail(f"bridge {bridge_id}.direction must be one of "
                  f"{_DIRECTIONS}")
        if "extensions" in bridge:
            _extensions(bridge["extensions"],
                        f"bridge {bridge_id}.extensions")
        if "lossy" in bridge and not (
                isinstance(bridge["lossy"], list)
                and all(isinstance(x, str) and x for x in bridge["lossy"])):
            _fail(f"bridge {bridge_id}.lossy must be a list of strings")
    return d


def load(path=None):
    """Load and validate the registry (default: the shipped one)."""
    p = pathlib.Path(path) if path is not None else REG
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise ValueError(f"formats registry {p}: invalid JSON: {exc}") \
            from exc
    return validate_registry(data)


def extension_of(path):
    """Lowercase extension without dot, or '' when there is none.

    A hidden name like ``.psd`` has no stem and therefore no extension;
    ``x.psd.bak`` is ``bak`` (unknown), never ``psd``.
    """
    if isinstance(path, os.PathLike):
        path = os.fspath(path)
    if not isinstance(path, str) or not path.strip():
        raise ValueError("path must be a non-empty string")
    if any(ord(c) < 32 or ord(c) == 127 for c in path):
        raise ValueError("path contains control characters")
    name = path.strip().replace("\\", "/").rstrip("/").rsplit("/", 1)[-1]
    stem, dot, ext = name.rpartition(".")
    if not dot or not stem or not ext:
        return ""
    return ext.lower()


def app_for(path, registry=None):
    """Suite apps that own this file's extension; [] when unknown."""
    ext = extension_of(path)
    if not ext:
        return []
    reg = registry if registry is not None else load()
    return [a for a in reg["apps"] if ext in a["extensions"]]


def is_known_format(path, registry=None):
    return bool(app_for(path, registry=registry))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: formats.py <file>", file=sys.stderr)
        raise SystemExit(2)
    try:
        matches = app_for(sys.argv[1])
    except (ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1)
    if not matches:
        print(f"unknown format: {sys.argv[1]!r} is not in the ArtCraft "
              "interchange registry", file=sys.stderr)
        raise SystemExit(1)
    print(json.dumps(matches, indent=2))
