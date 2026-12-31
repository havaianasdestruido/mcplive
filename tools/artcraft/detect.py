#!/usr/bin/env python3
"""Detect an MCPLive install the way a suite launcher/hub would.

Checks, in order: explicit --bin, $MCPLIVE_BIN, PATH (mcplive, mcplive-cli),
desktop entry ultimate.quack.mcplive.desktop (XDG dirs), then an MCP
initialize probe over stdio. Prints JSON; exit 0 only when the probe answers.

An explicit --bin or $MCPLIVE_BIN that is missing or not a regular file
fails closed (no silent fallback to a different binary on PATH): probing
the wrong install and reporting it as the requested one is worse than
reporting nothing.
"""
import argparse, json, os, pathlib, shutil, subprocess, sys

INIT = {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
    "protocolVersion": "2025-11-25", "capabilities": {},
    "clientInfo": {"name": "artcraft-detect", "version": "1"}}}

def _as_file(cand):
    return cand if cand and pathlib.Path(cand).is_file() else None

def find_binary(explicit=None):
    if explicit:
        return _as_file(explicit)
    env = os.environ.get("MCPLIVE_BIN")
    if env:
        return _as_file(env)
    return shutil.which("mcplive") or shutil.which("mcplive-cli")

def desktop_entry():
    bases = []
    xdg_home = os.environ.get("XDG_DATA_HOME")
    if xdg_home:
        bases.append(pathlib.Path(xdg_home))
    else:
        try:
            bases.append(pathlib.Path.home() / ".local/share")
        except RuntimeError:
            pass
    for d in os.environ.get("XDG_DATA_DIRS", "/usr/local/share:/usr/share").split(os.pathsep):
        if d:
            bases.append(pathlib.Path(d))
    for base in bases:
        p = base / "applications" / "ultimate.quack.mcplive.desktop"
        if p.is_file():
            return str(p)
    return None

def probe(binary, timeout=15, args=("--mcp",)):
    """MCP initialize probe. MCPLive takes --mcp; the ArtCraft gateway
    (craft-ai-mcp) takes --stdio, so callers probing it must pass that."""
    try:
        p = subprocess.run([binary, *args], input=json.dumps(INIT) + "\n",
                           capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return {"ok": False, "error": f"{binary} did not answer the MCP initialize probe within {timeout}s",
                "hint": f"check that {binary} is a current MCPLive build and not hung, then retry"}
    except OSError as e:
        return {"ok": False, "error": f"could not start {binary}: {e.strerror or e}",
                "hint": "check the path exists and is executable (chmod +x), or reinstall, then retry"}
    for line in p.stdout.splitlines()[:200]:
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        if not isinstance(msg, dict) or msg.get("id") != 1 or isinstance(msg.get("id"), bool):
            continue
        if "error" in msg:
            err = msg["error"] if isinstance(msg["error"], dict) else {}
            return {"ok": False, "error": f"{binary} answered initialize with an MCP error (code {err.get('code')}): {err.get('message')}",
                    "hint": "update MCPLive to a build with MCP support, then retry"}
        result = msg.get("result")
        if not isinstance(result, dict):
            continue
        info = result.get("serverInfo")
        if not isinstance(info, dict):
            info = {}
        return {"ok": True, "server": info.get("name"), "version": info.get("version"),
                "protocol": result.get("protocolVersion")}
    return {"ok": False, "error": f"{binary} gave no MCP initialize result (exit {p.returncode})",
            "hint": f"check that {binary} supports '{args[0] if args else '--mcp'}' and is a current build, then retry",
            "stderr": p.stderr[-300:]}

def detect(explicit=None):
    binary = find_binary(explicit)
    result = {"binary": binary, "desktop": desktop_entry(),
              "bundle": "ultimate.quack.mcplive", "mcp": None}
    if binary:
        result["mcp"] = probe(binary)
    result["detected"] = bool(binary and result["mcp"] and result["mcp"]["ok"])
    if not result["detected"]:
        if explicit and not binary:
            result["error"] = f"explicit binary {explicit} does not exist or is not a file (no fallback to PATH)"
            result["hint"] = "check the --bin path, or omit it to search PATH/desktop entry"
        elif not binary:
            result["error"] = "no MCPLive binary found via $MCPLIVE_BIN, PATH or desktop entry"
            result["hint"] = "install MCPLive or pass --bin /path/to/mcplive"
        else:
            result["error"] = (result["mcp"] or {}).get("error", "MCP probe failed")
            result["hint"] = (result["mcp"] or {}).get("hint", "check the install, then retry")
    return result

if __name__ == "__main__":
    a = argparse.ArgumentParser(description=__doc__)
    a.add_argument("--bin")
    args = a.parse_args()
    r = detect(args.bin)
    print(json.dumps(r, indent=2))
    sys.exit(0 if r["detected"] else 1)
