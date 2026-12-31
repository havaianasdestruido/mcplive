"""Shared-asset index: LightCraft photos, materials, fonts, LUTs (Phase 31).

Indexing is duplicate- and symlink-safe: the same file reached through
a repeated root, a ``./`` spelling, a file symlink, or a symlinked
directory is indexed once (first-seen path wins); broken symlinks and
files that vanish or cannot be read mid-scan are skipped instead of
aborting the whole index; directory symlink cycles terminate.
Classification is deterministic (ordered kinds, never set iteration).
"""
from __future__ import annotations
import hashlib, json, os, tempfile
from dataclasses import asdict, dataclass
from pathlib import Path
from .catalog import shared_roots

KINDS = {
    "photo": {".jpg", ".jpeg", ".png", ".webp", ".tif", ".tiff", ".heic", ".dng", ".cr2", ".nef", ".arw"},
    "video": {".mp4", ".mov", ".mkv", ".webm"},
    "lut": {".cube", ".3dl", ".lut"},
    "font": {".ttf", ".otf", ".woff", ".woff2"},
    "material": {".png", ".jpg", ".exr", ".hdr", ".sbsar", ".mtlx"},
    "audio": {".wav", ".mp3", ".flac", ".ogg"},
}
# Ordered: first match wins. In the materials root .png/.jpg are
# materials, not photos; everywhere else photo precedes material.
ROOT_KIND = {"lightcraft_library": ("photo", "video"),
             "materials": ("material", "photo"),
             "fonts": ("font",), "luts": ("lut",)}
# Deterministic order for a caller-supplied set of kinds.
_KIND_ORDER = ("lut", "font", "material", "photo", "video", "audio")

@dataclass
class Asset:
    kind: str; path: str; name: str; source: str; size: int; sha256: str = ""
    def to_dict(self): return asdict(self)

def classify(path: Path, allowed) -> str | None:
    ext = path.suffix.lower()
    if isinstance(allowed, (set, frozenset)):
        allowed = [k for k in _KIND_ORDER if k in allowed]
    for kind in allowed:
        if ext in KINDS.get(kind, set()): return kind
    return None

def _walk(root: Path):
    """Yield files under root, following dir symlinks without cycles.

    A per-walk set of (st_dev, st_ino) means a symlinked subtree or a
    loop back to an ancestor is entered once per root; the same tree
    under another source is walked again (its kinds differ) and file
    dedupe in index_assets keeps the result unique. Unreadable or
    vanished entries are skipped.
    """
    visited_dirs, stack = set(), [root]
    while stack:
        d = stack.pop()
        try: st = d.stat()  # follows symlinks; broken link raises
        except OSError: continue
        key = (st.st_dev, st.st_ino)
        if key in visited_dirs: continue
        visited_dirs.add(key)
        try: entries = sorted(os.scandir(d), key=lambda e: e.name)
        except OSError: continue
        subdirs = []
        for e in entries:
            try:
                if e.is_dir(follow_symlinks=True): subdirs.append(Path(e.path))
                elif e.is_file(follow_symlinks=True): yield Path(e.path)
                # broken symlink / fifo / socket: not an asset, skip
            except OSError:
                continue
        stack.extend(reversed(subdirs))

def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""): h.update(chunk)
    return h.hexdigest()

def index_assets(roots=None, *, hash_files=False, limit=10000) -> list[Asset]:
    if not isinstance(limit, int) or isinstance(limit, bool) or limit < 0:
        raise ValueError(f"limit must be a non-negative int, got {limit!r}")
    roots = shared_roots() if roots is None else roots
    if not isinstance(roots, dict):
        raise ValueError("roots must be a mapping of source -> dir(s)")
    out, seen_files = [], set()
    for source, dirs in roots.items():
        allowed = ROOT_KIND.get(source, tuple(KINDS))
        if isinstance(dirs, (str, os.PathLike)): dirs = [dirs]
        for d in dirs:
            if len(out) >= limit: return out
            d = Path(d)
            if not d.is_dir(): continue  # missing or broken-symlink root
            root_resolved = d.resolve()
            for p in _walk(d):
                if len(out) >= limit: return out
                kind = classify(p, allowed)
                if not kind: continue
                try:
                    real = p.resolve()
                    if root_resolved not in real.parents and real != root_resolved:
                        continue  # a11: symlink escaping shared root not imported
                    if real in seen_files: continue
                    size = real.stat().st_size
                    digest = _sha256(p) if hash_files else ""
                except OSError:
                    continue  # vanished/unreadable mid-scan: skip, don't abort
                seen_files.add(real)
                out.append(Asset(kind, str(p), p.stem, source, size, digest))
    return out

def search(assets, query="", kind=None):
    q = query.lower()
    return [a for a in assets if (kind is None or a.kind == kind)
            and (not q or q in a.name.lower() or q in a.path.lower())]

def bin_manifest(assets, folder="ArtCraft") -> dict:
    """Manifest the MCPLive bin can consume: grouped, only bin-importable media.

    Deduplicated by path (first wins) and sorted by path, so the same
    index always emits the same manifest.
    """
    if not isinstance(folder, str) or not folder.strip("/"):
        raise ValueError(f"folder must be a non-empty string, got {folder!r}")
    folder = folder.strip("/")
    if any(part in ("", ".", "..") for part in folder.split("/")):
        raise ValueError(f"folder must be a plain relative path, got {folder!r}")
    unique = {}
    for a in assets: unique.setdefault(a.path, a)
    ordered = [unique[p] for p in sorted(unique)]
    items = [{"path": a.path, "name": a.name, "kind": a.kind, "source": a.source,
              "folder": f"{folder}/{a.source}"}
             for a in ordered if a.kind in ("photo", "video", "audio")]
    return {"format": "mcplive-artcraft-bin/1", "folder": folder, "items": items,
            "luts": [a.to_dict() for a in ordered if a.kind == "lut"],
            "fonts": [a.to_dict() for a in ordered if a.kind == "font"],
            "materials": [a.to_dict() for a in ordered if a.kind == "material"]}

def write_manifest(assets, dest, folder="ArtCraft") -> Path:
    """Write the manifest atomically (temp file + rename), creating parents."""
    dest = Path(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(bin_manifest(assets, folder), indent=2) + "\n"
    fd, tmp = tempfile.mkstemp(dir=dest.parent, prefix=dest.name + ".", suffix=".tmp")
    try:
        with os.fdopen(fd, "w") as f: f.write(text)
        os.replace(tmp, dest)
    except BaseException:
        try: os.unlink(tmp)
        except OSError: pass
        raise
    return dest
