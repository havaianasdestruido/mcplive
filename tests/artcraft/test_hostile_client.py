#!/usr/bin/env python3
"""Hostile-server tests for the ArtCraft MCP client + proxy (Phase 27, A03).

Compiles the real client/proxy headers into a harness and runs them
against hostile_mcp_server.py in each misbehaviour mode. Every scenario
asserts observable behaviour: ok/error, error text, tool count, and that
the call returns well inside a bound (no hang, no false success).
Run: python3 tests/artcraft/test_hostile_client.py
"""
import json, os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).parents[2]
SERVER = ROOT / "tests/artcraft/hostile_mcp_server.py"


def build(tmp):
    exe = pathlib.Path(tmp) / "harness"
    flags = subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "Qt6Core"], text=True).split()
    subprocess.check_call(
        ["g++", "-std=c++17", "-fPIC", "-O1",
         "-I", str(ROOT / "src"), "-I", str(ROOT / "src/mcp/tools"),
         str(ROOT / "tests/artcraft/hostile_client_harness.cpp"),
         str(ROOT / "src/mcp/tools/artcraft_tools.cpp"),
         str(ROOT / "src/mcp/tools/toolregistry.cpp"),
         *flags, "-o", str(exe)])
    wrapper = pathlib.Path(tmp) / "photocraft-cli"  # A01: ART_CRAFT_CLI file must name the app
    wrapper.write_text(f'#!/bin/sh\nexec python3 "{SERVER}"\n')
    wrapper.chmod(0o755)
    return exe, wrapper


def run(exe, wrapper, mode, op, extra_env=None):
    env = dict(os.environ, HOSTILE_MODE=mode, ART_CRAFT_CLI=str(wrapper))
    if extra_env:
        env.update(extra_env)
    try:
        p = subprocess.run([str(exe), str(SERVER), op], env=env,
                           capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return None, "HUNG >60s"
    lines = [json.loads(l) for l in p.stdout.splitlines() if l.startswith("{")]
    if not lines:
        return None, f"no output rc={p.returncode} stderr={p.stderr[:300]}"
    return lines, ""


# (name, mode, op, env, check(lines)->bool, why)
SCENARIOS = [
    ("baseline ok", "ok", "list+call", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1 and l[1]["ok"], "sane server works"),
    ("silent server times out", "silent", "list", None,
     lambda l: not l[0]["ok"] and "timeout" in l[0]["error"].lower()
     and l[0]["elapsedMs"] < 9000, "timeout error, bounded"),
    ("recovery after timeout", "flaky-silent-first", "list2", {"HOSTILE_MARKER": "MARKER"},
     lambda l: not l[0]["ok"] and l[1]["ok"] and l[1]["tools"] == 1,
     "poisoned process reset, fresh handshake succeeds"),
    ("invalid JSON is an error", "invalid-json", "list", None,
     lambda l: not l[0]["ok"] and "invalid" in l[0]["error"].lower()
     and l[0]["elapsedMs"] < 9000, "garbage must not read as empty success"),
    ("JSON-RPC error surfaces, stream stays usable", "error-list", "list+call", None,
     lambda l: not l[0]["ok"] and "model not loaded" in l[0]["error"] and l[1]["ok"],
     "error message propagated; next call on same process works"),
    ("giant tools/list (50k)", "giant", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 50000 and l[0]["elapsedMs"] < 15000,
     "large but sane list parsed whole"),
    ("oversize message capped", "oversize", "list", {"HARNESS_TIMEOUT_MS": "30000"},
     lambda l: not l[0]["ok"] and "too large" in l[0]["error"].lower()
     and l[0]["elapsedMs"] < 15000,
     "40MB single message rejected by explicit cap, no unbounded buffering"),
    ("death mid-response", "die-mid", "list", None,
     lambda l: not l[0]["ok"] and "exited" in l[0]["error"].lower()
     and l[0]["elapsedMs"] < 9000, "fast, honest 'exited', not a timeout"),
    ("death on initialize", "die-on-init", "list", None,
     lambda l: not l[0]["ok"] and "exited" in l[0]["error"].lower()
     and "boom" in l[0]["error"] and l[0]["elapsedMs"] < 9000,
     "stderr tail included in error"),
    ("stderr flood does not deadlock", "stderr-flood", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1 and l[0]["elapsedMs"] < 15000,
     "5MB stderr drained while waiting for stdout"),
    ("wrong id only is not success", "wrong-id-only", "list", None,
     lambda l: not l[0]["ok"] and l[0]["elapsedMs"] < 9000,
     "impostor response rejected (times out waiting for ours)"),
    ("wrong id then right id", "wrong-then-right", "list", None,
     lambda l: l[0]["ok"] and l[0]["value"]["tools"][0]["name"] == "adjust",
     "stale/mismatched response skipped, ours accepted"),
    ("notification before response", "notify-before", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1,
     "notification not mistaken for the response"),
    ("server request before response", "server-request-before", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1,
     "server->client request not mistaken for the response"),
    ("trickle without newline hits total deadline", "trickle", "list", None,
     lambda l: not l[0]["ok"] and "timeout" in l[0]["error"].lower()
     and l[0]["elapsedMs"] < 9000, "deadline is total, not per-read"),
    ("chunked response reassembled", "chunked-ok", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1, "partial reads buffered"),
    ("tools/list pagination merged", "paginate", "list", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 2, "nextCursor followed"),
    ("pagination cursor loop rejected", "paginate-loop", "list", None,
     lambda l: not l[0]["ok"] and l[0]["elapsedMs"] < 9000,
     "repeated cursor errors instead of looping forever"),
    ("non-object result is an error", "result-array", "list", None,
     lambda l: not l[0]["ok"], "array result must not read as empty success"),
    ("response without result/error is an error", "empty-response", "list", None,
     lambda l: not l[0]["ok"], "empty response must not read as success"),
    ("proxy tools ok + proxyName", "ok", "proxy-tools", None,
     lambda l: l[0]["ok"] and l[0]["value"]["tools"][0]["proxyName"]
     == "artcraft.photocraft.adjust", "proxy naming"),
    ("proxy caps giant tool list", "giant", "proxy-tools", {"HOSTILE_N": "5000"},
     lambda l: l[0]["ok"] and l[0]["tools"] == 1000
     and l[0]["truncated"] is True and l[0]["totalTools"] == 5000,
     "caller context protected, truncation disclosed"),
    ("proxy drops malformed tool entries", "bad-tool-entries", "proxy-tools", None,
     lambda l: l[0]["ok"] and l[0]["tools"] == 1,
     "non-object/nameless entries not forwarded as phantom tools"),
    ("proxy call ok", "ok", "proxy-call", None,
     lambda l: l[0]["ok"], "forwarded call"),
    ("proxy rejects empty tool name", "ok", "proxy-call-empty", None,
     lambda l: not l[0]["ok"] and "tool" in l[0]["error"].lower(),
     "empty tool not forwarded"),
    ("proxy rejects non-object arguments", "ok", "proxy-call-badargs", None,
     lambda l: not l[0]["ok"] and "arguments" in l[0]["error"].lower(),
     "arguments not silently replaced with {}"),
    ("proxy maps tool isError to error", "call-iserror", "proxy-call", None,
     lambda l: not l[0]["ok"] and "export failed" in l[0]["error"],
     "tool-level failure is not reported as proxy success"),
    ("proxy unknown app", "ok", "proxy-unknown", None,
     lambda l: not l[0]["ok"], "unknown app errors"),
    ("proxy surfaces server JSON-RPC error", "error-list", "proxy-tools", None,
     lambda l: not l[0]["ok"] and "model not loaded" in l[0]["error"],
     "hostile error reaches proxy caller"),
]


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe, wrapper = build(tmp)
        for name, mode, op, extra, check, why in SCENARIOS:
            env = dict(extra) if extra else None
            if env and env.get("HOSTILE_MARKER") == "MARKER":
                env["HOSTILE_MARKER"] = str(pathlib.Path(tmp) / f"marker-{mode}")
            lines, err = run(exe, wrapper, mode, op, env)
            ok = False
            if lines is not None:
                try:
                    ok = bool(check(lines))
                except Exception as e:  # assertion shape mismatch = failure
                    err = f"check raised {e!r} lines={lines}"
            print(f"{'PASS' if ok else 'FAIL'}  {name} — {why}"
                  + ("" if ok else f"  [{err or lines}]"))
            failures += 0 if ok else 1
    print(f"\n{len(SCENARIOS) - failures}/{len(SCENARIOS)} hostile scenarios passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
