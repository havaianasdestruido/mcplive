#!/usr/bin/env python3
"""Shared suite templates (Phase 29): validate mcplive-template.json.

Strict by contract: missing/duplicated placeholder slots, unknown suite
apps, a format the named app does not own, and a broken profile all raise
``ValueError`` naming the field. Never ``assert``/``KeyError`` — asserts
vanish under ``python3 -O`` and a KeyError does not say which slot broke.
"""
import json
import pathlib
import re
import sys

_SLOT = re.compile(r"^[a-z0-9][a-z0-9_-]*$")
_FORMAT = re.compile(r"^[a-z0-9]+$")
_TRACK_KINDS = ("video", "audio", "subtitle")
_MAX_DIM = 65536


def _fail(msg):
    raise ValueError(f"shared template: {msg}")


def _positive_int(value, field, maximum=_MAX_DIM):
    if isinstance(value, bool) or not isinstance(value, int) \
            or not 0 < value <= maximum:
        _fail(f"{field} must be an integer in 1..{maximum}")
    return value


def _registry_apps():
    """{app_id: extensions} from the formats registry, or None if the
    sibling module/registry is unavailable (structural checks still run)."""
    try:
        import formats
        return {a["id"]: a["extensions"] for a in formats.load()["apps"]}
    except Exception:
        return None


def validate(t, required_slots=None):
    """Validate a parsed template; True or ValueError naming the field.

    ``required_slots`` optionally names placeholder slots the caller
    needs filled; a template missing any of them is rejected by name.
    """
    if not isinstance(t, dict):
        _fail("top level must be an object")
    if t.get("kind") != "shared-template":
        _fail("kind must be 'shared-template'")
    if t.get("schema") != 1 or isinstance(t.get("schema"), bool):
        _fail("schema must be 1")
    if not isinstance(t.get("name"), str) or not t["name"].strip():
        _fail("name must be a non-empty string")

    profile = t.get("profile")
    if not isinstance(profile, dict):
        _fail("profile must be an object with width/height/fps")
    _positive_int(profile.get("width"), "profile.width")
    _positive_int(profile.get("height"), "profile.height")
    fps = profile.get("fps")
    if not isinstance(fps, list) or len(fps) != 2:
        _fail("profile.fps must be [numerator, denominator]")
    _positive_int(fps[0], "profile.fps[0]", maximum=1000000)
    _positive_int(fps[1], "profile.fps[1]", maximum=1000000)

    tracks = t.get("tracks")
    if not isinstance(tracks, list) or not tracks:
        _fail("tracks must be a non-empty list")
    track_names = set()
    for track in tracks:
        if not isinstance(track, dict):
            _fail("each track must be an object")
        if track.get("kind") not in _TRACK_KINDS:
            _fail(f"track kind {track.get('kind')!r} must be one of "
                  f"{_TRACK_KINDS}")
        name = track.get("name")
        if not isinstance(name, str) or not name.strip():
            _fail("each track needs a non-empty name")
        if name in track_names:
            _fail(f"duplicate track name {name!r}")
        track_names.add(name)

    placeholders = t.get("placeholders")
    if not isinstance(placeholders, list):
        _fail("placeholders must be a list (possibly empty)")
    apps = _registry_apps()
    slots = set()
    for ph in placeholders:
        if not isinstance(ph, dict):
            _fail("each placeholder must be an object")
        slot = ph.get("slot")
        if not isinstance(slot, str) or not _SLOT.match(slot):
            _fail(f"placeholder slot {slot!r} is missing or not a slug "
                  "(no path separators/traversal)")
        if slot in slots:
            _fail(f"duplicate placeholder slot {slot!r}")
        slots.add(slot)
        app = ph.get("app")
        if not isinstance(app, str) or not app:
            _fail(f"placeholder {slot!r} is missing its app")
        fmt = ph.get("format")
        if not isinstance(fmt, str) or not _FORMAT.match(fmt):
            _fail(f"placeholder {slot!r} format {fmt!r} must be a bare "
                  "lowercase extension")
        if apps is not None:
            if app not in apps:
                _fail(f"placeholder {slot!r} names unknown suite app "
                      f"{app!r}")
            if fmt not in apps[app]:
                _fail(f"placeholder {slot!r}: {app} does not own format "
                      f"{fmt!r} (owns {apps[app]})")
    if required_slots is not None:
        missing = [s for s in required_slots if s not in slots]
        if missing:
            _fail(f"missing required placeholder slot(s): "
                  f"{', '.join(missing)}")
    return True


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print("usage: templates.py <template.json>", file=sys.stderr)
        raise SystemExit(2)
    try:
        data = json.loads(pathlib.Path(sys.argv[1]).read_text(
            encoding="utf-8"))
        validate(data)
    except (ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        raise SystemExit(1)
    print("ok")
