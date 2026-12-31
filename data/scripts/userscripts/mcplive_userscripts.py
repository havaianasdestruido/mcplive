#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""User-script discovery, manifest validation and permission model (Phase 18).

This module is the reference implementation for how mcplive finds user
scripts, validates their ``manifest.json`` and reasons about the
permissions they declare. It is deliberately stdlib-only and has no
editor dependency, so the GUI, the MCP layer and a plain terminal can
all share exactly the same rules::

    python3 mcplive_userscripts.py discover [--json] [ROOT ...]
    python3 mcplive_userscripts.py validate SCRIPT_DIR [--json]

Layout: one directory per script, named after the script id, holding
``manifest.json`` plus the entry point it declares (default
``main.py``)::

    <root>/cut-silences/manifest.json
    <root>/cut-silences/main.py

Roots have an *origin* -- ``bundled`` (shipped with the editor),
``user`` (installed by the user, e.g. ``$XDG_DATA_HOME/mcplive/scripts``)
and ``project`` (inside a project folder someone may have sent you).
Origin drives the trust rules in :func:`discover`: a user script may
shadow a bundled one (that is how you override a built-in), but a
project script may never shadow anything, because opening somebody
else's project must not silently replace a script you already trust.

Security honesty: scripts run in-process as Python. Declared
permissions gate the mcplive API surface only; they are **not** a
sandbox -- a script can ``import os`` regardless of what it declares.
The controls here therefore aim at informed consent, not containment:
strict manifest validation (fail closed on anything unknown), a
permission fingerprint so an updated script that asks for more must be
re-approved, and a static audit that warns when the source plainly
uses a capability it did not declare. Only run scripts you trust;
project-origin scripts are never auto-run and need explicit trust.
See dev-docs/userscripts.md for the full model.
"""

from __future__ import annotations

import ast
import hashlib
import json
import os
import re
import sys
from dataclasses import dataclass, field
from pathlib import Path

MANIFEST_NAME = "manifest.json"
MANIFEST_VERSION = 1
SUPPORTED_API_VERSIONS = frozenset({1})
MAX_MANIFEST_BYTES = 64 * 1024
MAX_SCRIPTS_PER_ROOT = 512

# Closed permission vocabulary. An unknown permission is a hard error,
# never ignored: a newer script on an older host must refuse to run
# rather than run with a capability the host does not understand.
PERMISSIONS = {
    "project.read": "Read the open project, timeline and clips",
    "project.edit": "Edit the timeline through the script API (one undo step)",
    "bin.import": "Import media files into the project bin",
    "fs.read": "Read files inside the allowed roots",
    "fs.write": "Write files inside the allowed roots",
    "network": "Access the network",
    "process.exec": "Run external programs",
    "ai.models": "Use locally installed AI models (Phase 15)",
    "render": "Start renders/exports",
}
# Shown separately in any consent UI; granting these is granting the
# machine, not just the timeline.
HIGH_RISK_PERMISSIONS = frozenset({"network", "process.exec", "fs.write"})

PARAMETER_TYPES = frozenset(
    {"number", "integer", "boolean", "string", "enum", "color", "time", "file"}
)

_ID_RE = re.compile(r"^[a-z0-9]+(?:[._-][a-z0-9]+)*$")
_VERSION_RE = re.compile(r"^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$")
_PARAM_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_COLOR_RE = re.compile(r"^#[0-9a-fA-F]{6}(?:[0-9a-fA-F]{2})?$")

_MANIFEST_KEYS = frozenset(
    {
        "manifest_version",
        "id",
        "name",
        "description",
        "version",
        "author",
        "license",
        "homepage",
        "entry",
        "api_version",
        "permissions",
        "parameters",
        "categories",
    }
)
_PARAMETER_KEYS = frozenset(
    {"name", "type", "label", "description", "default", "min", "max", "choices", "required"}
)


@dataclass
class Parameter:
    name: str
    type: str
    label: str = ""
    description: str = ""
    default: object = None
    minimum: float | None = None
    maximum: float | None = None
    choices: list | None = None
    required: bool = False


@dataclass
class Manifest:
    id: str
    name: str
    description: str
    version: str
    entry: str = "main.py"
    api_version: int = 1
    author: str = ""
    license: str = ""
    homepage: str = ""
    permissions: tuple = ()
    parameters: tuple = ()
    categories: tuple = ()

    @property
    def high_risk_permissions(self) -> tuple:
        return tuple(p for p in self.permissions if p in HIGH_RISK_PERMISSIONS)


@dataclass
class DiscoveredScript:
    manifest: Manifest | None
    directory: Path
    origin: str  # "bundled" | "user" | "project"
    errors: list = field(default_factory=list)
    warnings: list = field(default_factory=list)

    @property
    def valid(self) -> bool:
        return self.manifest is not None and not self.errors

    @property
    def id(self) -> str:
        return self.manifest.id if self.manifest else self.directory.name


@dataclass
class DiscoveryResult:
    scripts: list = field(default_factory=list)  # list[DiscoveredScript], valid + invalid
    diagnostics: list = field(default_factory=list)  # root-level problems, strings

    @property
    def valid_scripts(self) -> list:
        return [s for s in self.scripts if s.valid]


# ---------------------------------------------------------------------------
# Path safety
# ---------------------------------------------------------------------------

def resolve_inside(root: Path, relative: str) -> Path | None:
    """Resolve ``relative`` under ``root``; None if it escapes.

    Rejects absolute paths, ``..`` components and symlink escapes
    (the fully resolved path must stay inside the resolved root).
    """
    if not relative or os.path.isabs(relative):
        return None
    if any(part == ".." for part in Path(relative).parts):
        return None
    root_resolved = root.resolve()
    candidate = (root_resolved / relative).resolve()
    if candidate != root_resolved and root_resolved not in candidate.parents:
        return None
    return candidate


# ---------------------------------------------------------------------------
# Manifest validation
# ---------------------------------------------------------------------------

def _check_parameter(raw, index, errors):
    where = f"parameters[{index}]"
    if not isinstance(raw, dict):
        errors.append(f"{where}: must be an object")
        return None
    unknown = set(raw) - _PARAMETER_KEYS
    if unknown:
        errors.append(f"{where}: unknown key(s): {', '.join(sorted(unknown))}")
    name = raw.get("name")
    if not isinstance(name, str) or not _PARAM_NAME_RE.match(name):
        errors.append(f"{where}: 'name' must match [a-z][a-z0-9_]*")
        return None
    ptype = raw.get("type")
    if ptype not in PARAMETER_TYPES:
        errors.append(f"{where} ({name}): unknown type {ptype!r}")
        return None
    param = Parameter(
        name=name,
        type=ptype,
        label=str(raw.get("label", "")),
        description=str(raw.get("description", "")),
        default=raw.get("default"),
        minimum=raw.get("min"),
        maximum=raw.get("max"),
        choices=raw.get("choices"),
        required=bool(raw.get("required", False)),
    )
    for bound in ("minimum", "maximum"):
        value = getattr(param, bound)
        if value is not None and (not isinstance(value, (int, float)) or isinstance(value, bool)):
            errors.append(f"{where} ({name}): '{bound}' must be a number")
    if (
        isinstance(param.minimum, (int, float))
        and isinstance(param.maximum, (int, float))
        and param.minimum > param.maximum
    ):
        errors.append(f"{where} ({name}): min is greater than max")
    if ptype == "enum":
        if not isinstance(param.choices, list) or not param.choices:
            errors.append(f"{where} ({name}): enum needs a non-empty 'choices' list")
        elif param.default is not None and param.default not in param.choices:
            errors.append(f"{where} ({name}): default is not one of the choices")
    elif param.choices is not None:
        errors.append(f"{where} ({name}): 'choices' is only valid for enum parameters")
    if param.default is not None:
        _check_parameter_default(param, where, errors)
    elif param.required:
        pass  # required with no default is fine: the UI/MCP caller must supply it
    return param


def _check_parameter_default(param, where, errors):
    value, ptype = param.default, param.type
    ok = {
        "number": isinstance(value, (int, float)) and not isinstance(value, bool),
        "integer": isinstance(value, int) and not isinstance(value, bool),
        "boolean": isinstance(value, bool),
        "string": isinstance(value, str),
        "file": isinstance(value, str),
        "enum": True,  # membership checked above
        "color": isinstance(value, str) and bool(_COLOR_RE.match(value)),
        "time": isinstance(value, (int, float)) and not isinstance(value, bool) and value >= 0,
    }[ptype]
    if not ok:
        errors.append(f"{where} ({param.name}): default {value!r} does not fit type '{ptype}'")
        return
    if ptype in ("number", "integer", "time"):
        if isinstance(param.minimum, (int, float)) and value < param.minimum:
            errors.append(f"{where} ({param.name}): default is below min")
        if isinstance(param.maximum, (int, float)) and value > param.maximum:
            errors.append(f"{where} ({param.name}): default is above max")


def validate_manifest(data) -> tuple:
    """Validate parsed manifest JSON. Returns (Manifest|None, errors, warnings).

    Strict on purpose: unknown keys, unknown permissions and unknown
    parameter types are errors, so a typo (``permisions``) or a future
    capability can never slip through silently. Forward compatibility
    goes through bumping ``manifest_version``.
    """
    errors, warnings = [], []
    if not isinstance(data, dict):
        return None, ["manifest must be a JSON object"], warnings
    unknown = set(data) - _MANIFEST_KEYS
    if unknown:
        errors.append(f"unknown key(s): {', '.join(sorted(unknown))}")
    if data.get("manifest_version") != MANIFEST_VERSION:
        errors.append(
            f"manifest_version must be {MANIFEST_VERSION}, got {data.get('manifest_version')!r}"
        )

    script_id = data.get("id")
    if not isinstance(script_id, str) or not _ID_RE.match(script_id) or len(script_id) > 64:
        errors.append("'id' must be a lowercase slug like 'cut-silences' (max 64 chars)")
    name = data.get("name")
    if not isinstance(name, str) or not name.strip() or len(name) > 80:
        errors.append("'name' is required (max 80 chars)")
    description = data.get("description")
    if not isinstance(description, str) or not description.strip() or len(description) > 500:
        errors.append("'description' is required (max 500 chars): say what the script does")
    version = data.get("version")
    if not isinstance(version, str) or not _VERSION_RE.match(version):
        errors.append("'version' must be semver-like, e.g. '1.0.0'")
    api_version = data.get("api_version", 1)
    if api_version not in SUPPORTED_API_VERSIONS:
        errors.append(
            f"api_version {api_version!r} not supported by this host "
            f"(supported: {sorted(SUPPORTED_API_VERSIONS)})"
        )
    entry = data.get("entry", "main.py")
    if not isinstance(entry, str) or not entry.endswith(".py"):
        errors.append("'entry' must be a relative .py path inside the script directory")
    homepage = data.get("homepage", "")
    if homepage and not (isinstance(homepage, str) and homepage.startswith("https://")):
        errors.append("'homepage' must be an https:// URL")

    permissions = data.get("permissions", [])
    if not isinstance(permissions, list) or not all(isinstance(p, str) for p in permissions):
        errors.append("'permissions' must be a list of strings")
        permissions = []
    else:
        for perm in permissions:
            if perm not in PERMISSIONS:
                errors.append(f"unknown permission {perm!r} (known: {', '.join(sorted(PERMISSIONS))})")
        if len(set(permissions)) != len(permissions):
            errors.append("'permissions' contains duplicates")
    if "project.edit" in permissions and "project.read" not in permissions:
        warnings.append("declares project.edit without project.read; most edits need to read first")

    parameters, seen_names = [], set()
    raw_parameters = data.get("parameters", [])
    if not isinstance(raw_parameters, list):
        errors.append("'parameters' must be a list")
        raw_parameters = []
    for index, raw in enumerate(raw_parameters):
        param = _check_parameter(raw, index, errors)
        if param is None:
            continue
        if param.name in seen_names:
            errors.append(f"duplicate parameter name {param.name!r}")
            continue
        seen_names.add(param.name)
        if not param.description:
            warnings.append(f"parameter {param.name!r} has no description (the UI shows it verbatim)")
        parameters.append(param)

    categories = data.get("categories", [])
    if not isinstance(categories, list) or not all(isinstance(c, str) for c in categories):
        errors.append("'categories' must be a list of strings")
        categories = []

    if errors:
        return None, errors, warnings
    manifest = Manifest(
        id=script_id,
        name=name.strip(),
        description=description.strip(),
        version=version,
        entry=entry,
        api_version=api_version,
        author=str(data.get("author", "")),
        license=str(data.get("license", "")),
        homepage=homepage,
        permissions=tuple(permissions),
        parameters=tuple(parameters),
        categories=tuple(categories),
    )
    return manifest, errors, warnings


def load_script(directory: Path, origin: str) -> DiscoveredScript:
    """Load and validate one script directory; never raises."""
    script = DiscoveredScript(manifest=None, directory=directory, origin=origin)
    manifest_path = directory / MANIFEST_NAME
    try:
        # Read at most cap+1 bytes: checking the size after read_bytes()
        # lets a hostile multi-GB (or FIFO) manifest OOM/hang discovery.
        with manifest_path.open("rb") as fh:
            raw = fh.read(MAX_MANIFEST_BYTES + 1)
    except OSError as exc:
        script.errors.append(f"cannot read {MANIFEST_NAME}: {exc.strerror or exc}")
        return script
    if len(raw) > MAX_MANIFEST_BYTES:
        script.errors.append(f"{MANIFEST_NAME} is larger than {MAX_MANIFEST_BYTES} bytes")
        return script
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError, RecursionError) as exc:
        # Deeply nested JSON (<64 KiB of "[[[[...") raises RecursionError,
        # not JSONDecodeError; load_script promises never to raise.
        script.errors.append(f"{MANIFEST_NAME} is not valid JSON: {exc}")
        return script
    manifest, errors, warnings = validate_manifest(data)
    script.errors.extend(errors)
    script.warnings.extend(warnings)
    if manifest is None:
        return script
    # The directory name is the id: prevents one script impersonating
    # another by copying its manifest into a differently named folder.
    if manifest.id != directory.name:
        script.errors.append(
            f"manifest id {manifest.id!r} does not match directory name {directory.name!r}"
        )
        return script
    entry_path = resolve_inside(directory, manifest.entry)
    if entry_path is None:
        script.errors.append(f"entry {manifest.entry!r} escapes the script directory")
        return script
    if not entry_path.is_file():
        script.errors.append(f"entry {manifest.entry!r} does not exist")
        return script
    script.manifest = manifest
    return script


# ---------------------------------------------------------------------------
# Discovery
# ---------------------------------------------------------------------------

def default_user_root(env=None, home=None) -> Path:
    """Where user-installed scripts live (XDG on Linux, sane elsewhere)."""
    env = os.environ if env is None else env
    override = env.get("MCPLIVE_USER_SCRIPTS_DIR")
    if override:
        return Path(override.split(os.pathsep)[0]).expanduser()
    xdg = env.get("XDG_DATA_HOME")
    base = Path(xdg).expanduser() if xdg else (Path(home) if home else Path.home()) / ".local" / "share"
    return base / "mcplive" / "scripts"


def discover(roots) -> DiscoveryResult:
    """Scan ``roots`` = iterable of (origin, Path), in priority order.

    Later roots win over earlier ones *except* that a project-origin
    script never shadows a bundled/user script with the same id (it is
    reported invalid instead). Symlinked script directories are only
    accepted from the user root, where linking your own checkout is a
    normal dev workflow; in bundled/project roots a symlink could
    point anywhere on disk. Broken scripts are returned with their
    errors so the UI can show *why* a script is unavailable instead of
    silently dropping it. Discovery never raises.
    """
    result = DiscoveryResult()
    by_id = {}
    for origin, root in roots:
        root = Path(root)
        if not root.is_dir():
            result.diagnostics.append(f"{origin} root {root} does not exist (skipped)")
            continue
        try:
            children = sorted(root.iterdir(), key=lambda p: p.name)
        except OSError as exc:
            result.diagnostics.append(f"cannot list {origin} root {root}: {exc}")
            continue
        count = 0
        for child in children:
            if child.name.startswith(".") or not child.is_dir():
                continue
            count += 1
            if count > MAX_SCRIPTS_PER_ROOT:
                result.diagnostics.append(
                    f"{origin} root {root}: more than {MAX_SCRIPTS_PER_ROOT} scripts, rest ignored"
                )
                break
            if child.is_symlink() and origin != "user":
                script = DiscoveredScript(None, child, origin)
                script.errors.append("symlinked script directories are only allowed in the user root")
                result.scripts.append(script)
                continue
            script = load_script(child, origin)
            if script.valid:
                existing = by_id.get(script.id)
                if existing is not None and origin == "project" and existing.origin != "project":
                    script.errors.append(
                        f"project script may not shadow the {existing.origin} script {script.id!r}"
                    )
                    script.manifest = None
                    result.scripts.append(script)
                    continue
                if existing is not None:
                    existing.warnings.append(
                        f"shadowed by the {origin} script of the same id in {child.parent}"
                    )
                    result.scripts.remove(existing)
                by_id[script.id] = script
            result.scripts.append(script)
    result.scripts.sort(key=lambda s: (s.id, s.origin))
    return result


# ---------------------------------------------------------------------------
# Grants: fingerprint + permission diff
# ---------------------------------------------------------------------------

def manifest_fingerprint(manifest: Manifest) -> str:
    """Hash of everything a grant decision depends on.

    The host stores grants keyed by (id, fingerprint) *outside* the
    script directory. If an update changes the entry point or asks for
    new permissions, the fingerprint changes and the user is asked
    again -- a script cannot silently escalate after being trusted.
    """
    payload = json.dumps(
        {
            "id": manifest.id,
            "entry": manifest.entry,
            "api_version": manifest.api_version,
            "permissions": sorted(manifest.permissions),
        },
        sort_keys=True,
    )
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()


def permission_diff(granted, requested) -> dict:
    """{'added': [...], 'removed': [...]} between two permission sets."""
    granted, requested = set(granted), set(requested)
    return {"added": sorted(requested - granted), "removed": sorted(granted - requested)}


def requires_regrant(granted_fingerprint: str | None, manifest: Manifest) -> bool:
    return granted_fingerprint != manifest_fingerprint(manifest)


# ---------------------------------------------------------------------------
# Static audit (advisory, NOT a sandbox)
# ---------------------------------------------------------------------------

# module -> (permission it implies, human label)
_AUDIT_MODULES = {
    "subprocess": ("process.exec", "runs external programs (subprocess)"),
    "socket": ("network", "opens network sockets (socket)"),
    "urllib": ("network", "accesses the network (urllib)"),
    "http": ("network", "accesses the network (http)"),
    "requests": ("network", "accesses the network (requests)"),
    "os": (None, "uses os (filesystem/process access is possible)"),
    "shutil": (None, "uses shutil (filesystem access is possible)"),
    "ctypes": (None, "uses ctypes (native code; treat as full machine access)"),
}


def audit_source(source: str, manifest: Manifest) -> list:
    """Warn when the entry source plainly uses an undeclared capability.

    Advisory only: Python is dynamic and this catches the honest or
    careless cases, not a determined attacker. Its job is to make the
    consent prompt truthful for ordinary scripts.
    """
    warnings = []
    try:
        tree = ast.parse(source)
    except (SyntaxError, RecursionError, MemoryError) as exc:
        return [f"entry point does not parse: {exc}"]
    declared = set(manifest.permissions)
    for node in ast.walk(tree):
        modules = []
        if isinstance(node, ast.Import):
            modules = [alias.name.split(".")[0] for alias in node.names]
        elif isinstance(node, ast.ImportFrom) and node.module:
            modules = [node.module.split(".")[0]]
        for module in modules:
            if module in _AUDIT_MODULES:
                permission, label = _AUDIT_MODULES[module]
                if permission and permission not in declared:
                    warnings.append(f"source {label} but does not declare {permission!r}")
                elif permission is None:
                    warnings.append(f"source {label}")
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name):
            if node.func.id in ("eval", "exec"):
                warnings.append(f"source uses {node.func.id}() (dynamic code execution)")
            elif node.func.id == "open" and "fs.write" not in declared and "fs.read" not in declared:
                warnings.append("source uses open() but declares neither fs.read nor fs.write")
    return sorted(set(warnings))


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def _script_to_dict(script: DiscoveredScript) -> dict:
    data = {
        "id": script.id,
        "origin": script.origin,
        "directory": str(script.directory),
        "valid": script.valid,
        "errors": script.errors,
        "warnings": script.warnings,
    }
    if script.manifest:
        m = script.manifest
        data.update(
            name=m.name,
            description=m.description,
            version=m.version,
            entry=m.entry,
            permissions=list(m.permissions),
            high_risk_permissions=list(m.high_risk_permissions),
            fingerprint=manifest_fingerprint(m),
            parameters=[
                {"name": p.name, "type": p.type, "label": p.label, "default": p.default,
                 "required": p.required}
                for p in m.parameters
            ],
        )
    return data


def main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    as_json = "--json" in argv
    argv = [a for a in argv if a != "--json"]
    if not argv or argv[0] not in ("discover", "validate"):
        print(__doc__.split("Layout:")[0].strip(), file=sys.stderr)
        return 2
    command, args = argv[0], argv[1:]
    if command == "validate":
        if len(args) != 1:
            print("usage: validate SCRIPT_DIR [--json]", file=sys.stderr)
            return 2
        script = load_script(Path(args[0]), "user")
        if script.valid:
            entry = resolve_inside(script.directory, script.manifest.entry)
            with entry.open(encoding="utf-8", errors="replace") as fh:
                source = fh.read(1024 * 1024 + 1)
            if len(source) > 1024 * 1024:
                script.warnings.append("entry point larger than 1 MiB; static audit skipped")
            else:
                script.warnings.extend(audit_source(source, script.manifest))
        payload = _script_to_dict(script)
        if as_json:
            print(json.dumps(payload, indent=2))
        else:
            status = "OK" if script.valid else "INVALID"
            print(f"{status} {payload['id']} ({script.directory})")
            for error in script.errors:
                print(f"  error: {error}")
            for warning in script.warnings:
                print(f"  warning: {warning}")
        return 0 if script.valid else 1
    roots = [("user", Path(a)) for a in args] or [("user", default_user_root())]
    result = discover(roots)
    if as_json:
        print(json.dumps(
            {"scripts": [_script_to_dict(s) for s in result.scripts],
             "diagnostics": result.diagnostics},
            indent=2,
        ))
    else:
        for diagnostic in result.diagnostics:
            print(f"note: {diagnostic}")
        for script in result.scripts:
            status = "OK " if script.valid else "BAD"
            perms = ",".join(script.manifest.permissions) if script.manifest else "-"
            print(f"{status} [{script.origin}] {script.id}  permissions: {perms}")
            for error in script.errors:
                print(f"     error: {error}")
            for warning in script.warnings:
                print(f"     warning: {warning}")
    return 0 if all(s.valid for s in result.scripts) else 1


if __name__ == "__main__":
    raise SystemExit(main())
