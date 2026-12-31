#!/usr/bin/env python3
"""Validate mcplive.craft-app.json against the rules craft-launcher enforces.

Rules mirrored from storytold/craft-launcher crates/core/src/catalog.rs:
- id == name.lower().replace(' ', '-'), and a plain slug (no path tricks)
- community apps must not live under storytold/ (case-insensitive: GitHub
  owner names are), repo is exactly owner/name, not a URL
- bundle id present (community app brings its own), reverse-DNS shaped
- binary is a bare file name, never a path (no ../../bin/sh, no /bin/sh)
- colours are [r,g,b] bytes (bools are not bytes)
- platforms, when present, are ones the launcher knows
Hostile shapes (non-object manifest, non-string name, ...) are reported as
validation errors, never tracebacks.
"""
import json, re, sys, pathlib

SLUG = re.compile(r"^[a-z0-9][a-z0-9-]*$")
REPO = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
BUNDLE = re.compile(r"^[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+$")
BINARY = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_.-]*$")
PLATFORMS = {"linux", "windows", "macos"}

def validate(m):
    if not isinstance(m, dict):
        return [f"manifest must be a JSON object, got {type(m).__name__}"]
    errs = []
    name, mid = m.get("name"), m.get("id")
    if not isinstance(name, str) or not name.strip():
        errs.append("name must be a non-empty string")
    elif name.lower().replace(" ", "-") != mid:
        errs.append("id must equal name.lower().replace(' ','-')")
    if not isinstance(mid, str) or not SLUG.match(mid):
        errs.append("id must be a slug [a-z0-9-]")
    repo = m.get("repo")
    if not isinstance(repo, str) or not REPO.match(repo) or ".." in repo:
        errs.append("repo must be exactly owner/name")
    elif m.get("kind") == "community" and repo.split("/")[0].lower() == "storytold":
        errs.append("community app repo must not be under storytold/")
    if m.get("kind") not in ("official", "community"):
        errs.append("kind must be official|community")
    bundle = m.get("bundle")
    if not isinstance(bundle, str) or not BUNDLE.match(bundle):
        errs.append("bundle must be a reverse-DNS id (community app brings its own)")
    binary = m.get("binary")
    if not isinstance(binary, str) or not BINARY.match(binary) or ".." in binary:
        errs.append("binary must be a bare file name, not a path")
    for k in ("color", "ink_light", "ink_dark"):
        v = m.get(k)
        if not (isinstance(v, list) and len(v) == 3
                and all(isinstance(x, int) and not isinstance(x, bool) and 0 <= x <= 255 for x in v)):
            errs.append(f"{k} must be [r,g,b] bytes")
    for k in ("tagline", "publisher"):
        if not isinstance(m.get(k), str) or not m[k].strip():
            errs.append(f"{k} required")
    platforms = m.get("platforms")
    if platforms is not None and not (isinstance(platforms, list) and platforms
                                      and all(p in PLATFORMS for p in platforms)):
        errs.append(f"platforms must be a non-empty subset of {sorted(PLATFORMS)}")
    cli = m.get("cli") if isinstance(m.get("cli"), dict) else {}
    if cli.get("name") != binary:
        errs.append(f"cli.name must equal binary {binary!r} (no separate mcplive-cli exists), got {cli.get('name')!r}")
    if cli.get("mcp_args") != ["--mcp"] or cli.get("bridge_args") != ["--mcp-bridge"]:
        errs.append("cli.mcp_args must be ['--mcp'] and cli.bridge_args ['--mcp-bridge']")
    site = m.get("site")
    if site is not None and not (isinstance(site, str) and site.startswith("https://")):
        errs.append("site must be an https URL")
    return errs

if __name__ == "__main__":
    p = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "packaging/artcraft/mcplive.craft-app.json")
    try:
        errs = validate(json.loads(p.read_text(encoding="utf-8-sig")))
    except FileNotFoundError:
        print(f"error: {p} does not exist; check the path and retry"); sys.exit(2)
    except json.JSONDecodeError as e:
        print(f"error: {p} is not valid JSON ({e.msg} at line {e.lineno} column {e.colno}); fix that spot and retry"); sys.exit(2)
    except OSError as e:
        print(f"error: could not read {p}: {e.strerror or e}; check permissions and retry"); sys.exit(2)
    print("\n".join(errs) if errs else f"OK {p}")
    sys.exit(1 if errs else 0)
