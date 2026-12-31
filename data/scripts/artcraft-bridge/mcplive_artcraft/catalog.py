"""ArtCraft suite catalog + helper-CLI discovery (Phase 31).

Facts grounded in public docs (2026-12-30): each Craft app ships a
``<app>-cli`` helper whose ``mcp`` subcommand is a stdio MCP server;
launchers look in $ART_CRAFT_CLI, ~/.local/bin, /usr/local/bin,
/opt/homebrew/bin and /Applications/<App>.app/Contents/MacOS/.
LightCraft is the photo-library app (``lightcraft-cli mcp``,
``--library DIR``, default ``~/Pictures/LightCraft Library``; a
$LIGHTCRAFT_LIBRARY override is passed through as ``--library``).
The app list mirrors the Phase 25 catalog (20 apps, same order/ids).
MCP argv is NOT uniform (real-app tests A08/A10, 2026-12-30):
PhotoCraft/FigCraft/DesignCraft/WordCraft refuse plain ``mcp`` and
require both ``--automation-read-root``/``--automation-write-root``
(existing dirs); LightCraft/FilmCraft reject those flags. Only the
proven set gets roots; extend it only with a real-app test.
No ArtCraft code/assets are copied; this only locates user installs.
"""
from __future__ import annotations
import os, platform, shutil
from dataclasses import dataclass
from pathlib import Path

APPS = {
    "photocraft": ("PhotoCraft", "image editing"),
    "lightcraft": ("LightCraft", "photo libraries"),
    "vectorcraft": ("VectorCraft", "vector graphics"),
    "figcraft": ("FigCraft", "UI design"),
    "designcraft": ("DesignCraft", "design/layout"),
    "wordcraft": ("WordCraft", "documents"),
    "deckcraft": ("DeckCraft", "presentations"),
    "gridcraft": ("GridCraft", "spreadsheets"),
    "pdfcraft": ("PdfCraft", "PDF documents"),
    "effectcraft": ("EffectCraft", "effects"),
    "filmcraft": ("FilmCraft", "video"),
    "soundcraft": ("SoundCraft", "audio"),
    "cadcraft": ("CADCraft", "CAD drawings"),
    "anicraft": ("AniCraft", "keyframe animation"),
    "texturecraft": ("TextureCraft", "texture painting"),
    "materialcraft": ("MaterialCraft", "materials"),
    "solidcraft": ("SolidCraft", "3D CAD (community)"),
    "notecraft": ("NoteCraft", "notes"),
    "mailcraft": ("MailCraft", "email (community)"),
    "craft-anything": ("Craft Anything", "general tools"),
}

# Proven to refuse plain `mcp` (A08: photo/fig/design; A10: word).
NEEDS_AUTOMATION_ROOTS = frozenset(
    {"photocraft", "figcraft", "designcraft", "wordcraft"})

@dataclass(frozen=True)
class AppInstall:
    slug: str; name: str; domain: str; cli: str | None
    @property
    def available(self) -> bool: return self.cli is not None
    def mcp_command(self, *extra: str, env=None, home=None) -> list[str]:
        if not self.cli: raise FileNotFoundError(f"{self.name} helper CLI ({self.slug}-cli) not found; install the app + helper from the Craft suite")
        env = os.environ if env is None else env
        cmd = [self.cli, "mcp"]
        if self.slug in NEEDS_AUTOMATION_ROOTS and not any(
                a.startswith("--automation-") for a in extra):
            base = env.get("MCPLIVE_ARTCRAFT_AUTOMATION_ROOT")
            root = (Path(base) / self.slug if base else
                    (Path.home() if home is None else Path(home))
                    / ".local" / "share" / "mcplive"
                    / "artcraft-automation" / self.slug)
            root.mkdir(parents=True, exist_ok=True)  # missing root = fatal
            cmd += ["--automation-read-root", str(root),
                    "--automation-write-root", str(root)]
        if (self.slug == "lightcraft" and env.get("LIGHTCRAFT_LIBRARY")
                and "--library" not in extra):
            cmd += ["--library", env["LIGHTCRAFT_LIBRARY"]]
        return cmd + list(extra)

def _candidates(slug: str, name: str, env=None, home=None, system=None):
    env = os.environ if env is None else env
    home = Path.home() if home is None else Path(home)
    system = platform.system() if system is None else system
    exe = f"{slug}-cli" + (".exe" if system == "Windows" else "")
    if env.get("ART_CRAFT_CLI"):
        # Global override names ONE app's CLI (or a dir holding them);
        # it must not make every app "installed" with the same binary
        # (same rule as the C++ discovery, A01).
        cand = Path(env["ART_CRAFT_CLI"].strip())
        if cand.is_dir(): yield cand / exe
        elif cand.name == exe: yield cand
    per_app = slug.upper().replace("-", "_") + "_CLI"  # CRAFT_ANYTHING_CLI
    if env.get(per_app): yield Path(env[per_app])
    yield home / ".local" / "bin" / exe
    yield Path("/usr/local/bin") / exe
    yield Path("/opt/homebrew/bin") / exe
    yield Path("/usr/bin") / exe
    yield Path("/Applications") / f"{name}.app" / "Contents" / "MacOS" / exe
    if system == "Windows":
        for base in (env.get("LOCALAPPDATA"), env.get("ProgramFiles"), env.get("ProgramFiles(x86)")):
            if base: yield Path(base) / "Programs" / "ArtCraft" / name / exe if "LOCAL" in str(base) or base == env.get("LOCALAPPDATA") else Path(base) / "ArtCraft" / name / exe

def find_cli(slug: str, **kw) -> str | None:
    name = APPS[slug][0]
    for c in _candidates(slug, name, **kw):
        if c.is_file() and os.access(c, os.X_OK): return str(c)
    # PATH fallback honours an injected env (tests/isolation), like the
    # candidate search above; production env is os.environ either way.
    env = kw.get("env")
    return shutil.which(f"{slug}-cli",
                        path=env.get("PATH", "") if env is not None else None)

def discover(**kw) -> list[AppInstall]:
    return [AppInstall(s, n, d, find_cli(s, **kw)) for s, (n, d) in APPS.items()]

def shared_roots(env=None, home=None) -> dict[str, list[Path]]:
    """Where shared suite assets live, per kind. Only existing dirs returned by caller filter."""
    env = os.environ if env is None else env
    home = Path.home() if home is None else Path(home)
    roots = {
        "lightcraft_library": [Path(env["LIGHTCRAFT_LIBRARY"])] if env.get("LIGHTCRAFT_LIBRARY") else [home / "Pictures" / "LightCraft Library"],
        "materials": [home / "ArtCraft" / "Materials", home / ".local" / "share" / "artcraft" / "materials"],
        "fonts": [home / "ArtCraft" / "Fonts", home / ".local" / "share" / "fonts", Path("/usr/share/fonts")],
        "luts": [home / "ArtCraft" / "LUTs", home / ".local" / "share" / "artcraft" / "luts"],
    }
    if env.get("ARTCRAFT_SHARED_DIR"):
        base = Path(env["ARTCRAFT_SHARED_DIR"])
        roots = {k: [base / k] + v for k, v in roots.items()}
    return roots
