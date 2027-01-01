#!/usr/bin/env python3
"""Generate assistant MCP config with BOTH servers: ArtCraft gateway + MCPLive.

Formats (client docs checked 2026-12-31, dev-docs/mcp/clients.md):
- json:            {"mcpServers": {...}}             Claude Code .mcp.json, Claude Desktop
- cursor:          {"mcpServers": {.. "type":"stdio"}} Cursor .cursor/mcp.json
- vscode:          {"servers": {.. "type":"stdio"}}    VS Code .vscode/mcp.json
- vscode-portable: {"mcpServers": {.. "type":"stdio"}} VS Code Copilot .mcp.json
- codex:           [mcp_servers.<name>] TOML           Codex config.toml
                   (MCPLive gets startup_timeout_sec: Qt cold start can
                   exceed Codex's 30s handshake default on a slow machine)

--merge <file> inserts/updates only our two keys, preserving everything else.
The merge owns the MCPLive and ArtCraft keys: merging without a gateway
removes a stale ArtCraft entry, so repeated merges converge (idempotent).
A config that is not a JSON object (or whose server map is not an object,
or JSONC with comments) is refused with the file left byte-identical.
Writes are atomic (temp file + rename in the same directory), keep the
existing file's permissions, and follow a symlinked config to its target.
"""
import argparse, json, os, pathlib, sys, tempfile

OWNED = ("MCPLive", "ArtCraft")
# fmt -> (top-level key, entry must declare "type": "stdio")
JSON_FORMATS = {
    "json": ("mcpServers", False),
    "cursor": ("mcpServers", True),
    "vscode": ("servers", True),
    "vscode-portable": ("mcpServers", True),
}
CODEX_STARTUP_TIMEOUT_SEC = 120

def _clean_roots(roots):
    seen, out = set(), []
    for r in roots or []:
        r = str(r).strip()
        if not r or r in seen:
            continue
        if os.pathsep in r or "\n" in r or "\r" in r:
            raise ValueError(f"root {r!r} contains a path-list separator or newline")
        seen.add(r)
        out.append(r)
    return out

def servers(mcplive, gateway, roots, bridge):
    if not isinstance(mcplive, str) or not mcplive.strip():
        raise ValueError("mcplive command must be a non-empty string")
    if gateway is not None and (not isinstance(gateway, str) or not gateway.strip()):
        raise ValueError("gateway command must be non-empty (or omitted)")
    s = {"MCPLive": {"command": mcplive, "args": ["--mcp-bridge" if bridge else "--mcp"]}}
    roots = _clean_roots(roots)
    if roots:
        # path-list separated: ':' on POSIX, ';' on Windows (drive letters!)
        s["MCPLive"]["env"] = {"MCPLIVE_MCP_ROOTS": os.pathsep.join(roots)}
    if gateway:
        s["ArtCraft"] = {"command": gateway, "args": ["--stdio"]}
    return s

def render(fmt, srv):
    if fmt in JSON_FORMATS:
        key, typed = JSON_FORMATS[fmt]
        entries = {k: ({"type": "stdio", **v} if typed else v) for k, v in srv.items()}
        return json.dumps({key: entries}, indent=2) + "\n"
    if fmt != "codex":
        raise ValueError(f"unknown format {fmt!r}")
    out = []
    for name, v in srv.items():
        out.append(f"[mcp_servers.{name}]")
        out.append(f"command = {json.dumps(v['command'])}")
        out.append(f"args = {json.dumps(v['args'])}")
        if name == "MCPLive":
            out.append(f"startup_timeout_sec = {CODEX_STARTUP_TIMEOUT_SEC}")
        if "env" in v:
            out.append(f"[mcp_servers.{name}.env]")
            for k, val in v["env"].items():
                out.append(f"{k} = {json.dumps(val)}")
        out.append("")
    return "\n".join(out)

def _atomic_write(path, text):
    # Follow a symlinked config (dotfiles) instead of replacing the link.
    target = path.resolve() if path.is_symlink() else path
    target.parent.mkdir(parents=True, exist_ok=True)
    mode = target.stat().st_mode & 0o777 if target.exists() else 0o644
    fd, tmp = tempfile.mkstemp(dir=target.parent, prefix=target.name + ".", suffix=".tmp")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, mode)
        os.replace(tmp, target)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise

def merge_json(path, fmt, srv):
    p = pathlib.Path(path)
    if p.is_dir():
        raise ValueError(f"{p} is a directory, not a config file")
    data = {}
    if p.exists():
        raw = p.read_text(encoding="utf-8-sig")  # tolerate a BOM
        if raw.strip():
            try:
                data = json.loads(raw)
            except ValueError as e:
                raise ValueError(
                    f"{p} is not plain JSON ({e}); refusing to merge, file untouched. "
                    "JSONC comments/trailing commas must be removed first.") from e
    if not isinstance(data, dict):
        raise ValueError(f"{p}: top level must be a JSON object, got {type(data).__name__}; file untouched")
    if fmt not in JSON_FORMATS:
        raise ValueError(f"merge supports JSON formats {sorted(JSON_FORMATS)}, not {fmt!r}")
    key, typed = JSON_FORMATS[fmt]
    existing = data.setdefault(key, {})
    if not isinstance(existing, dict):
        raise ValueError(f"{p}: {key!r} must be an object, got {type(existing).__name__}; file untouched")
    for name in OWNED:
        if name not in srv:
            existing.pop(name, None)  # converge: no stale gateway entry
    for name, v in srv.items():
        existing[name] = ({"type": "stdio", **v} if typed else v)
    _atomic_write(p, json.dumps(data, indent=2, ensure_ascii=False) + "\n")
    return data

if __name__ == "__main__":
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument("--format", choices=[*JSON_FORMATS, "codex"], default="json")
    a.add_argument("--mcplive", default="mcplive")
    a.add_argument("--gateway", default="craft-ai-mcp", help="ArtCraft gateway binary; empty string omits it")
    a.add_argument("--root", action="append", default=[])
    a.add_argument("--bridge", action="store_true", help="live GUI bridge instead of headless")
    a.add_argument("--merge", help="merge into existing JSON config file (all formats except codex)")
    args = a.parse_args()
    try:
        srv = servers(args.mcplive, args.gateway or None, args.root, args.bridge)
        if args.merge:
            if args.format == "codex":
                sys.exit("--merge supports the JSON formats; for codex append the printed TOML")
            merge_json(args.merge, args.format, srv)
            print(f"merged MCPLive{'+ArtCraft' if args.gateway else ''} into {args.merge}")
        else:
            print(render(args.format, srv), end="")
    except (ValueError, OSError) as e:
        sys.exit(f"error: {e}")
