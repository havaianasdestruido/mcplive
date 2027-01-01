#!/usr/bin/env python3
"""A12 strict packaging/acceptance layer for MCPLive x ArtCraft (Phases 33-34).

Additive, dependency-free (stdlib only). It does not replace the existing
tools; it validates their outputs strictly and fails closed:

- manifest: exact key allowlist, exact types (bool is not an int here),
  slug/bundle/repo/site/platform/file-type/cli shapes;
- MCP config: generation + strict re-parse of json/cursor/vscode/vscode-portable/codex(TOML),
  merge that preserves foreign servers and rejects malformed input;
- detection: explicit binary must exist and be executable (no silent
  fallback), PATH search, desktop-entry Exec parsing;
- probe: initialize + notifications/initialized + tools/list over stdio,
  validating jsonrpc envelope, ids, protocolVersion and serverInfo;
  each server is probed with ITS OWN argv (mcplive --mcp/--mcp-bridge,
  gateway --stdio) -- a mock that ignores argv cannot pass acceptance;
- docs: fenced sh blocks are checked (shlex-parseable, allowlisted
  commands, referenced tool paths, known flags) without executing them.

Run `python3 tools/artcraft/a12_strict.py acceptance` for the mock
end-to-end acceptance, or import the functions from tests.
"""
import argparse
import json
import os
import pathlib
import re
import shlex
import stat
import subprocess
import sys
import tempfile

try:
    import tomllib
except ModuleNotFoundError:  # pragma: no cover - py<3.11
    tomllib = None

BUNDLE = "ultimate.quack.mcplive"
PLATFORMS = {"linux", "windows", "macos"}
MANIFEST_KEYS = {
    "$comment", "binary", "bundle", "cli", "color", "file_types",
    "former_bundles", "former_ids", "former_names", "former_repo", "id",
    "ink_dark", "ink_light", "kind", "mac_bundle_name", "mac_team",
    "msi_publisher", "name", "platforms", "publisher", "repo", "site",
    "tagline",
}
_SLUG = re.compile(r"^[a-z0-9]+(?:-[a-z0-9]+)*$")
_BUNDLE = re.compile(r"^[a-z][a-z0-9]*(?:\.[a-z][a-z0-9-]*)+$")
_REPO = re.compile(r"^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
_EXT = re.compile(r"^\.[a-z0-9]+$")


class StrictError(ValueError):
    pass


def _is_int(v):
    return isinstance(v, int) and not isinstance(v, bool)


def _nonempty_str(v):
    return isinstance(v, str) and bool(v.strip()) and "\x00" not in v


# ---------------------------------------------------------------- manifest
def validate_manifest_strict(m):
    """Return list of errors; empty means valid. Never raises on bad input."""
    errs = []
    if not isinstance(m, dict):
        return ["manifest must be a JSON object"]
    extra = set(m) - MANIFEST_KEYS
    missing = MANIFEST_KEYS - set(m)
    if extra:
        errs.append(f"unknown keys: {sorted(extra)}")
    if missing:
        errs.append(f"missing keys: {sorted(missing)}")

    name, mid = m.get("name"), m.get("id")
    if not _nonempty_str(name):
        errs.append("name must be a non-empty string")
    if not (isinstance(mid, str) and _SLUG.match(mid)):
        errs.append("id must be a lowercase slug")
    elif _nonempty_str(name) and name.lower().replace(" ", "-") != mid:
        errs.append("id must equal name.lower().replace(' ', '-')")
    if m.get("kind") not in ("official", "community"):
        errs.append("kind must be official|community")
    repo = m.get("repo")
    if not (isinstance(repo, str) and _REPO.match(repo)):
        errs.append("repo must be owner/name")
    elif m.get("kind") == "community" and repo.split("/")[0] == "storytold":
        errs.append("community app repo must not be under storytold/")
    site = m.get("site")
    if not (isinstance(site, str) and site.startswith("https://")
            and not any(c.isspace() for c in site)):
        errs.append("site must be an https URL without whitespace")
    bundle = m.get("bundle")
    if not (isinstance(bundle, str) and _BUNDLE.match(bundle)):
        errs.append("bundle must be a reverse-DNS id")
    for k in ("color", "ink_light", "ink_dark"):
        v = m.get(k)
        if not (isinstance(v, list) and len(v) == 3
                and all(_is_int(x) and 0 <= x <= 255 for x in v)):
            errs.append(f"{k} must be [r,g,b] bytes (bool rejected)")
    plats = m.get("platforms")
    if not (isinstance(plats, list) and plats
            and all(p in PLATFORMS for p in plats)
            and len(set(plats)) == len(plats)):
        errs.append("platforms must be a non-empty duplicate-free subset of linux/windows/macos")
    fts = m.get("file_types")
    if not (isinstance(fts, list) and fts
            and all(isinstance(x, str) and _EXT.match(x) for x in fts)
            and len(set(fts)) == len(fts)):
        errs.append("file_types must be duplicate-free .ext entries")
    for k in ("tagline", "publisher", "binary"):
        if not _nonempty_str(m.get(k)):
            errs.append(f"{k} must be a non-empty string")
    if isinstance(m.get("binary"), str) and ("/" in m["binary"] or "\\" in m["binary"]):
        errs.append("binary must be a bare executable name, not a path")
    cli = m.get("cli")
    if not isinstance(cli, dict) or set(cli) != {"name", "mcp_args", "bridge_args"}:
        errs.append("cli must have exactly name/mcp_args/bridge_args")
    else:
        if not _nonempty_str(cli["name"]):
            errs.append("cli.name must be a non-empty string")
        for k in ("mcp_args", "bridge_args"):
            v = cli[k]
            if not (isinstance(v, list) and v
                    and all(isinstance(x, str) and x.startswith("--") for x in v)):
                errs.append(f"cli.{k} must be a non-empty list of --flags")
    for k in ("former_bundles", "former_ids", "former_names"):
        v = m.get(k)
        if not (isinstance(v, list) and all(_nonempty_str(x) for x in v)):
            errs.append(f"{k} must be a list of non-empty strings")
    for k in ("former_repo", "mac_bundle_name", "mac_team", "msi_publisher"):
        if m.get(k) is not None and not _nonempty_str(m.get(k)):
            errs.append(f"{k} must be null or a non-empty string")
    if "$comment" in m and not isinstance(m["$comment"], str):
        errs.append("$comment must be a string")
    return errs


# ------------------------------------------------------------------- config
def _check_command(cmd, what):
    if not _nonempty_str(cmd) or any(ord(c) < 0x20 for c in cmd):
        raise StrictError(f"{what} command must be non-empty without control chars")
    return cmd


def build_servers(mcplive="mcplive", gateway="craft-ai-mcp", roots=(), bridge=False):
    _check_command(mcplive, "MCPLive")
    roots = list(roots)
    for r in roots:
        if not _nonempty_str(r) or not os.path.isabs(r):
            raise StrictError(f"root must be an absolute path: {r!r}")
        if os.pathsep in r:
            raise StrictError(f"root must not contain path separator {os.pathsep!r}: {r!r}")
    if len(set(roots)) != len(roots):
        raise StrictError("roots must not contain duplicates")
    srv = {"MCPLive": {"command": mcplive,
                       "args": ["--mcp-bridge" if bridge else "--mcp"]}}
    if roots:
        srv["MCPLive"]["env"] = {"MCPLIVE_MCP_ROOTS": os.pathsep.join(roots)}
    if gateway is not None:
        _check_command(gateway, "ArtCraft")
        srv["ArtCraft"] = {"command": gateway, "args": ["--stdio"]}
    return srv


JSON_FORMATS = {  # fmt -> (top-level key, entry declares type stdio)
    "json": ("mcpServers", False),
    "cursor": ("mcpServers", True),
    "vscode": ("servers", True),
    "vscode-portable": ("mcpServers", True),
}


def render_config(fmt, srv):
    if fmt in JSON_FORMATS:
        key, typed = JSON_FORMATS[fmt]
        entries = {k: ({"type": "stdio", **v} if typed else v)
                   for k, v in srv.items()}
        return json.dumps({key: entries}, indent=2) + "\n"
    if fmt == "codex":
        out = []
        for name in sorted(srv):
            v = srv[name]
            out.append(f"[mcp_servers.{name}]")
            out.append(f"command = {json.dumps(v['command'])}")
            out.append(f"args = {json.dumps(v['args'])}")
            if name == "MCPLive":
                out.append("startup_timeout_sec = 120")
            if "env" in v:
                out.append(f"[mcp_servers.{name}.env]")
                for k in sorted(v["env"]):
                    out.append(f"{k} = {json.dumps(v['env'][k])}")
            out.append("")
        return "\n".join(out)
    raise StrictError(f"unknown format {fmt!r}")


def parse_config(fmt, text):
    """Strictly parse a rendered config back to {name: server}; raises."""
    if fmt in JSON_FORMATS:
        try:
            data = json.loads(text)
        except ValueError as e:
            raise StrictError(f"invalid JSON: {e}") from e
        key, typed = JSON_FORMATS[fmt]
        if not isinstance(data, dict) or not isinstance(data.get(key), dict):
            raise StrictError(f"top level must be an object with object {key!r}")
        srv = {}
        for name, v in data[key].items():
            if not isinstance(v, dict):
                raise StrictError(f"server {name!r} must be an object")
            v = dict(v)
            if typed:
                if v.pop("type", None) != "stdio":
                    raise StrictError(f"server {name!r} must declare type stdio")
            srv[name] = v
        return srv
    if fmt == "codex":
        if tomllib is None:
            raise StrictError("tomllib unavailable (need Python 3.11+)")
        try:
            data = tomllib.loads(text)
        except Exception as e:
            raise StrictError(f"invalid TOML: {e}") from e
        srv = data.get("mcp_servers")
        if not isinstance(srv, dict):
            raise StrictError("TOML must contain [mcp_servers.*] tables")
        return srv
    raise StrictError(f"unknown format {fmt!r}")


def validate_servers(srv, bridge=False, require_gateway=True):
    """Assert the exact two-server contract; raises StrictError."""
    want = {"MCPLive", "ArtCraft"} if require_gateway else {"MCPLive"}
    if set(srv) != want:
        raise StrictError(f"servers must be exactly {sorted(want)}, got {sorted(srv)}")
    mc = srv["MCPLive"]
    _check_command(mc.get("command"), "MCPLive")
    if mc.get("args") != ["--mcp-bridge" if bridge else "--mcp"]:
        raise StrictError("MCPLive args must match headless/bridge mode exactly")
    if set(mc) - {"command", "args", "env", "startup_timeout_sec"}:
        raise StrictError("MCPLive has unknown keys")
    if "startup_timeout_sec" in mc and not (
            isinstance(mc["startup_timeout_sec"], int)
            and not isinstance(mc["startup_timeout_sec"], bool)
            and mc["startup_timeout_sec"] > 0):
        raise StrictError("startup_timeout_sec must be a positive integer")
    env = mc.get("env", {})
    if not isinstance(env, dict) or set(env) - {"MCPLIVE_MCP_ROOTS"}:
        raise StrictError("MCPLive env may only carry MCPLIVE_MCP_ROOTS")
    if "MCPLIVE_MCP_ROOTS" in env:
        parts = env["MCPLIVE_MCP_ROOTS"].split(os.pathsep)
        if not all(os.path.isabs(p) for p in parts) or len(set(parts)) != len(parts):
            raise StrictError("MCPLIVE_MCP_ROOTS must be duplicate-free absolute paths")
    if require_gateway:
        gw = srv["ArtCraft"]
        _check_command(gw.get("command"), "ArtCraft")
        if gw.get("args") != ["--stdio"] or set(gw) != {"command", "args"}:
            raise StrictError("ArtCraft gateway must be exactly command + [--stdio]")


def merge_config_text(fmt, existing_text, srv):
    """Pure merge: preserve foreign servers/keys, replace only ours.

    Rejects malformed existing config instead of overwriting it.
    """
    if fmt == "codex":
        raise StrictError("codex merge is append-only by hand; refusing to rewrite TOML")
    if fmt not in JSON_FORMATS:
        raise StrictError(f"unknown format {fmt!r}")
    key, typed = JSON_FORMATS[fmt]
    if existing_text is None or not existing_text.strip():
        data = {}
    else:
        try:
            data = json.loads(existing_text)
        except ValueError as e:
            raise StrictError(f"existing config is not valid JSON: {e}") from e
        if not isinstance(data, dict):
            raise StrictError("existing config top level must be an object")
        if key in data and not isinstance(data[key], dict):
            raise StrictError(f"existing {key!r} must be an object")
    merged = dict(data)
    servers = dict(merged.get(key, {}))
    for name, v in srv.items():
        servers[name] = {"type": "stdio", **v} if typed else v
    merged[key] = servers
    return json.dumps(merged, indent=2) + "\n"


def write_config_atomic(path, text):
    """Write via temp file in same dir + os.replace; no partial configs."""
    p = pathlib.Path(path)
    fd, tmp = tempfile.mkstemp(dir=str(p.parent), prefix=p.name + ".", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


# ---------------------------------------------------------------- detection
def _executable_file(p):
    p = pathlib.Path(p)
    return p.is_file() and os.access(p, os.X_OK)


def find_binary(explicit=None, env=None, path_dirs=None, names=("mcplive", "mcplive-cli")):
    """Explicit/env binary fails closed; otherwise search PATH dirs in order."""
    env = os.environ if env is None else env
    for cand, src in ((explicit, "--bin"), (env.get("MCPLIVE_BIN"), "$MCPLIVE_BIN")):
        if cand:
            if not _executable_file(cand):
                raise StrictError(f"{src}={cand!r} is not an executable file")
            return str(cand)
    if path_dirs is None:
        path_dirs = env.get("PATH", "").split(os.pathsep)
    for d in path_dirs:
        if not d:
            continue
        for n in names:
            cand = pathlib.Path(d) / n
            if _executable_file(cand):
                return str(cand)
    return None


def parse_desktop_exec(text):
    """Return argv[0] of Exec= in a desktop entry, or None. No shell."""
    in_entry = False
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("["):
            in_entry = line == "[Desktop Entry]"
            continue
        if in_entry and line.startswith("Exec="):
            raw = line[len("Exec="):].strip()
            # Strip freedesktop field codes (%f, %U, ...).
            raw = re.sub(r"%[a-zA-Z%]", "", raw).strip()
            try:
                parts = shlex.split(raw)
            except ValueError:
                return None
            return parts[0] if parts else None
    return None


def find_desktop_entry(dirs, bundle=BUNDLE):
    for d in dirs:
        p = pathlib.Path(d) / f"{bundle}.desktop"
        if p.is_file():
            return str(p)
    return None


# -------------------------------------------------------------------- probe
def _rpc(mid, method, params=None):
    msg = {"jsonrpc": "2.0", "method": method}
    if mid is not None:
        msg["id"] = mid
    if params is not None:
        msg["params"] = params
    return msg


def probe_argv(argv, timeout=15, runner=None):
    """Probe one MCP stdio server with its exact argv; validate strictly."""
    if not argv or not all(isinstance(a, str) and a for a in argv):
        raise StrictError("probe argv must be non-empty strings")
    payload = "\n".join(json.dumps(m) for m in (
        _rpc(1, "initialize", {"protocolVersion": "2025-11-25",
                               "capabilities": {},
                               "clientInfo": {"name": "a12-strict", "version": "1"}}),
        _rpc(None, "notifications/initialized"),
        _rpc(2, "tools/list"),
    )) + "\n"
    if runner is None:
        def runner(argv, payload, timeout):
            p = subprocess.run(argv, input=payload, capture_output=True,
                               text=True, timeout=timeout)
            return p.returncode, p.stdout, p.stderr
    try:
        rc, out, err = runner(list(argv), payload, timeout)
    except (OSError, subprocess.TimeoutExpired) as e:
        return {"ok": False, "argv": list(argv), "error": f"{type(e).__name__}: {e}"}
    by_id = {}
    for line in out.splitlines():
        if not line.strip():
            continue
        try:
            msg = json.loads(line)
        except ValueError:
            return {"ok": False, "argv": list(argv),
                    "error": f"non-JSON line on stdout: {line[:120]!r}"}
        if not isinstance(msg, dict) or msg.get("jsonrpc") != "2.0":
            return {"ok": False, "argv": list(argv), "error": "bad jsonrpc envelope"}
        if "id" in msg:
            if msg["id"] in by_id:
                return {"ok": False, "argv": list(argv), "error": "duplicate response id"}
            by_id[msg["id"]] = msg
    init = by_id.get(1, {})
    if "error" in init or not isinstance(init.get("result"), dict):
        return {"ok": False, "argv": list(argv), "error": "no initialize result",
                "stderr": err[-300:]}
    result = init["result"]
    info = result.get("serverInfo")
    if not _nonempty_str(result.get("protocolVersion")):
        return {"ok": False, "argv": list(argv), "error": "missing protocolVersion"}
    if not (isinstance(info, dict) and _nonempty_str(info.get("name"))
            and _nonempty_str(info.get("version"))):
        return {"ok": False, "argv": list(argv), "error": "missing serverInfo name/version"}
    tools = by_id.get(2, {})
    if "error" in tools or not isinstance(tools.get("result", {}).get("tools"), list):
        return {"ok": False, "argv": list(argv), "error": "no tools/list result"}
    return {"ok": True, "argv": list(argv), "server": info["name"],
            "version": info["version"], "protocol": result["protocolVersion"],
            "tools": len(tools["result"]["tools"]), "returncode": rc}


# --------------------------------------------------------------------- docs
KNOWN_FLAGS = {"--root", "--merge", "--format", "--bridge", "--mcplive",
               "--gateway", "--bin", "--help"}
DOC_COMMANDS = {"python3"}


def check_doc_commands(markdown, tool_exists=lambda p: True):
    """Verify fenced sh blocks are executable-shaped; never executes them."""
    errs, in_block, block_no = [], False, 0
    for lineno, line in enumerate(markdown.splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("```"):
            if not in_block and stripped in ("```sh", "```bash", "```shell"):
                in_block, block_no = True, block_no + 1
            elif in_block:
                in_block = False
            continue
        if not in_block or not stripped or stripped.startswith("#"):
            continue
        try:
            parts = shlex.split(stripped, comments=True)
        except ValueError as e:
            errs.append(f"line {lineno}: unparseable shell: {e}")
            continue
        if not parts:
            continue
        if parts[0] not in DOC_COMMANDS:
            errs.append(f"line {lineno}: command {parts[0]!r} not allowlisted")
            continue
        if len(parts) < 2 or not parts[1].startswith("tools/artcraft/"):
            errs.append(f"line {lineno}: expected a tools/artcraft/ script")
            continue
        if not tool_exists(parts[1]):
            errs.append(f"line {lineno}: referenced tool missing: {parts[1]}")
        for tok in parts[2:]:
            if tok.startswith("--") and tok.split("=")[0] not in KNOWN_FLAGS:
                errs.append(f"line {lineno}: unknown flag {tok!r}")
    if in_block:
        errs.append("unterminated fenced sh block")
    return errs


# --------------------------------------------------------------- acceptance
MOCK_TEMPLATE = '''#!/usr/bin/env python3
import json, sys
EXPECTED = {expected!r}
NAME = {name!r}
if sys.argv[1:] != EXPECTED:
    print("wrong argv: %r != %r" % (sys.argv[1:], EXPECTED), file=sys.stderr)
    sys.exit(64)
for line in sys.stdin:
    m = json.loads(line)
    if m.get("method") == "initialize":
        print(json.dumps({{"jsonrpc": "2.0", "id": m["id"], "result": {{
            "protocolVersion": "2025-11-25", "capabilities": {{"tools": {{}}}},
            "serverInfo": {{"name": NAME, "version": "0.0.0-mock"}}}}}}), flush=True)
    elif m.get("method") == "tools/list":
        print(json.dumps({{"jsonrpc": "2.0", "id": m["id"],
                           "result": {{"tools": []}}}}), flush=True)
'''


def make_mock(directory, name, expected_args):
    p = pathlib.Path(directory) / name
    p.write_text(MOCK_TEMPLATE.format(expected=list(expected_args), name=name),
                 encoding="utf-8")
    p.chmod(p.stat().st_mode | stat.S_IXUSR)
    return str(p)


def run_acceptance(manifest):
    """Mock end-to-end; returns list of (step, ok, detail)."""
    steps = []

    def step(name, fn):
        try:
            detail = fn() or ""
            steps.append((name, True, str(detail)))
        except Exception as e:  # acceptance reports, never crashes silently
            steps.append((name, False, f"{type(e).__name__}: {e}"))

    step("manifest strict-valid",
         lambda: (_ for _ in ()).throw(StrictError("; ".join(
             validate_manifest_strict(manifest))))
         if validate_manifest_strict(manifest) else "ok")
    with tempfile.TemporaryDirectory() as d:
        mcplive = make_mock(d, "mcplive", ["--mcp"])
        gateway = make_mock(d, "craft-ai-mcp", ["--stdio"])

        def detection():
            found = find_binary(env={"MCPLIVE_BIN": mcplive, "PATH": ""})
            assert found == mcplive, found
            apps = pathlib.Path(d) / "applications"
            apps.mkdir()
            (apps / f"{BUNDLE}.desktop").write_text(
                f"[Desktop Entry]\nExec={mcplive} %U\n", encoding="utf-8")
            entry = find_desktop_entry([str(apps)])
            assert entry and parse_desktop_exec(
                pathlib.Path(entry).read_text(encoding="utf-8")) == mcplive
            return "env + desktop Exec"
        step("detection env/PATH/desktop", detection)

        def configs():
            srv = build_servers(mcplive, gateway, roots=[d])
            for fmt in ("json", "cursor", "vscode", "vscode-portable", "codex"):
                validate_servers(parse_config(fmt, render_config(fmt, srv)))
            existing = json.dumps({"mcpServers": {"Other": {"command": "x"}},
                                   "unrelated": 1})
            merged = json.loads(merge_config_text("json", existing, srv))
            assert merged["mcpServers"]["Other"] == {"command": "x"}
            assert merged["unrelated"] == 1
            assert merge_config_text("json", json.dumps(merged), srv) == \
                json.dumps(merged, indent=2) + "\n", "merge not idempotent"
            return "json+cursor+vscode+vscode-portable+codex parse, merge preserves + idempotent"
        step("config generated valid (5 formats) + merge", configs)

        def probes():
            a = probe_argv([mcplive, "--mcp"])
            b = probe_argv([gateway, "--stdio"])
            assert a["ok"] and b["ok"], (a, b)
            wrong = probe_argv([gateway, "--mcp"])
            assert not wrong["ok"], "gateway probed with --mcp must fail"
            return f"mcplive={a['server']} gateway={b['server']} wrong-argv rejected"
        step("probe both servers with own argv (mock)", probes)

        def negatives():
            bad = dict(manifest, color=[True, 0, 0])
            assert validate_manifest_strict(bad), "bool colour accepted"
            try:
                merge_config_text("json", "{not json", build_servers())
            except StrictError:
                pass
            else:
                raise AssertionError("malformed existing config overwritten")
            try:
                find_binary(explicit=str(pathlib.Path(d) / "nope"), env={})
            except StrictError:
                pass
            else:
                raise AssertionError("missing explicit binary silently fell back")
            return "bool colour / malformed merge / missing explicit bin rejected"
        step("negative cases fail closed", negatives)
    return steps


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("command", choices=["acceptance", "validate-manifest",
                                        "check-doc"])
    ap.add_argument("path", nargs="?",
                    default="packaging/artcraft/mcplive.craft-app.json")
    args = ap.parse_args(argv)
    if args.command == "validate-manifest":
        m = json.loads(pathlib.Path(args.path).read_text(encoding="utf-8"))
        errs = validate_manifest_strict(m)
        print("\n".join(errs) if errs else f"OK {args.path}")
        return 1 if errs else 0
    if args.command == "check-doc":
        text = pathlib.Path(args.path).read_text(encoding="utf-8")
        errs = check_doc_commands(
            text, tool_exists=lambda p: pathlib.Path(p).is_file())
        print("\n".join(errs) if errs else f"OK {args.path}")
        return 1 if errs else 0
    manifest = json.loads(pathlib.Path(args.path).read_text(encoding="utf-8"))
    steps = run_acceptance(manifest)
    for name, ok, detail in steps:
        print(("PASS " if ok else "FAIL ") + name + (f" -- {detail}" if detail else ""))
    return 0 if all(ok for _, ok, _ in steps) else 1


if __name__ == "__main__":
    sys.exit(main())
