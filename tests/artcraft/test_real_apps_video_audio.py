#!/usr/bin/env python3
"""Strict opt-in test against the REAL video/audio ArtCraft apps.

Not run in CI: it executes third-party binaries, so it only runs when
ARTCRAFT_APPS_DIR points at a directory of extracted official releases
(<dir>/<app>/<app>-<ver>-linux-x86_64/bin/<app>-cli), e.g.
~/workspace/artcraft-apps/extracted from the storytold GitHub releases.
Absent app = explicit ABSENT line + failure unless --allow-absent: the
integration must report not-installed, never silently pass.

Per app, asserting observable behavior only:
  CLI  --version names the app and a version; --help exits 0.
  MCP  initialize returns serverInfo.name == app id; tools/list is
       non-empty with unique names and object inputSchemas; one safe
       read-only call succeeds where the app offers one; an unknown
       tool is an error (JSON-RPC error or isError) and the server
       still answers afterwards (error path, no desync/hang).
  Roots: apps that accept --automation-{read,write}-root must answer
       initialize with them (sandboxed mode MCPLive should use);
       FilmCraft 0.21.1 does not answer with roots and is exercised
       with plain `mcp` only -- recorded, not assumed for other apps.
Isolated HOME per app; every step time-bounded; process always reaped.
"""
import argparse, glob, json, os, re, select, subprocess, sys, tempfile

APPS = {  # id: (safe read-only tool or None, accepts automation roots)
    "filmcraft": ("command_list", False),
    "effectcraft": ("list_commands", True),
    "anicraft": (None, True),       # no no-arg read-only tool in 0.4.0
    "soundcraft": ("list_commands", True),
    "texturecraft": ("command_list", True),
    "materialcraft": (None, True),  # command_list needs args in 0.5.0
}

def find_cli(base, app):
    hits = sorted(glob.glob(os.path.join(base, app, "*", "bin", app + "-cli")))
    return hits[-1] if hits else None

class Mcp:
    def __init__(self, cmd, env, cwd):
        self.p = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True,
                                  env=env, cwd=cwd)
        self.buf = ""
    def send(self, obj):
        self.p.stdin.write(json.dumps(obj) + "\n"); self.p.stdin.flush()
    def recv(self, want_id, timeout=15):
        import time; deadline = time.time() + timeout
        while time.time() < deadline:
            if "\n" in self.buf:
                line, self.buf = self.buf.split("\n", 1)
                if not line.strip():
                    continue
                msg = json.loads(line)
                if msg.get("id") == want_id:
                    return msg
                continue  # notification / server request: skip, keep sync
            r, _, _ = select.select([self.p.stdout], [], [], 1)
            if r:
                chunk = os.read(self.p.stdout.fileno(), 65536).decode(errors="replace")
                if not chunk:
                    break
                self.buf += chunk
            elif self.p.poll() is not None:
                break
        raise TimeoutError(f"no response id={want_id} rc={self.p.poll()}")
    def close(self):
        try:
            self.p.kill(); self.p.wait(timeout=5)
        except Exception:
            pass

def check_app(base, app, safe_tool, roots):
    cli = find_cli(base, app)
    if not cli:
        return [f"ABSENT {app}: no {app}-cli under {base}/{app}/*/bin/"]
    errs = []
    with tempfile.TemporaryDirectory(prefix=f"a09-{app}-") as home:
        env = {**os.environ, "HOME": home, "XDG_CONFIG_HOME": home + "/.config",
               "XDG_DATA_HOME": home + "/.local/share",
               "XDG_CACHE_HOME": home + "/.cache"}
        for args, pat in [(["--version"], app + r"-cli \d+\.\d+"),
                          (["--help"], r"(?i)usage")]:
            r = subprocess.run([cli] + args, capture_output=True, text=True,
                               timeout=30, env=env)
            if r.returncode != 0 or not re.search(pat, r.stdout + r.stderr):
                errs.append(f"{app} {' '.join(args)} rc={r.returncode} "
                            f"out={(r.stdout + r.stderr)[:200]!r}")
        cmd = [cli, "mcp"] + (["--automation-read-root", home,
                               "--automation-write-root", home] if roots else [])
        m = Mcp(cmd, env, home)
        try:
            m.send({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
                "protocolVersion": "2025-06-18", "capabilities": {},
                "clientInfo": {"name": "mcplive-a09", "version": "1.0"}}})
            init = m.recv(1)
            name = (init.get("result") or {}).get("serverInfo", {}).get("name")
            if name != app:
                errs.append(f"{app} serverInfo.name={name!r}")
            m.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
            m.send({"jsonrpc": "2.0", "id": 2, "method": "tools/list", "params": {}})
            tools = (m.recv(2).get("result") or {}).get("tools") or []
            names = [t.get("name") for t in tools]
            if not tools or len(set(names)) != len(names):
                errs.append(f"{app} tools/list bad: {names[:5]}")
            if any((t.get("inputSchema") or {}).get("type") != "object"
                   for t in tools):
                errs.append(f"{app} tool without object inputSchema")
            if safe_tool:
                if safe_tool not in names:
                    errs.append(f"{app} safe tool {safe_tool} missing")
                else:
                    m.send({"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                            "params": {"name": safe_tool, "arguments": {}}})
                    call = m.recv(3)
                    if "error" in call or (call.get("result") or {}).get("isError"):
                        errs.append(f"{app} {safe_tool} errored: {str(call)[:200]}")
            # Error path: unknown tool must error, server must stay in sync.
            m.send({"jsonrpc": "2.0", "id": 4, "method": "tools/call",
                    "params": {"name": "a09_no_such_tool", "arguments": {}}})
            bad = m.recv(4)
            if "error" not in bad and not (bad.get("result") or {}).get("isError"):
                errs.append(f"{app} unknown tool not an error: {str(bad)[:200]}")
            m.send({"jsonrpc": "2.0", "id": 5, "method": "tools/list", "params": {}})
            if not ((m.recv(5).get("result") or {}).get("tools")):
                errs.append(f"{app} desynced after unknown-tool error")
        except Exception as e:  # timeout / EOF / bad JSON: integration error path
            errs.append(f"{app} MCP failed: {e!r}")
        finally:
            m.close()
    return errs

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--allow-absent", action="store_true")
    args = ap.parse_args()
    base = os.environ.get("ARTCRAFT_APPS_DIR")
    if not base:
        print("SKIP: set ARTCRAFT_APPS_DIR to extracted official releases")
        return 0
    fails = []
    bad_apps = 0
    for app, (safe, roots) in APPS.items():
        errs = check_app(base, app, safe, roots)
        absent = [e for e in errs if e.startswith("ABSENT")]
        if absent and args.allow_absent:
            print(absent[0], "(allowed)"); errs = []
        print(("FAIL " if errs else "ok   ") + app +
              ("" if not errs else "\n  " + "\n  ".join(errs)))
        fails += errs
        bad_apps += bool(errs)
    print(f"{'FAIL' if fails else 'ok'} {len(APPS) - bad_apps}/{len(APPS)} apps")
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
