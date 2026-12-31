#!/usr/bin/env python3
"""Hostile-argument fuzz for the `artcraft` proxy tool (A15).

Drives the real proxy through the real ToolRegistry against
echo_mcp_server.py (only tool "adjust" exists; every received call is
logged). Oracle: a hostile argument set must produce an actionable
error, must not be forwarded to the app (unless the case is explicitly
"forwarded, app rejects"), must return fast, and must not flood the
caller with a giant error. Legitimate unicode/nesting still succeeds.
Run: python3 tests/artcraft/test_fuzz_args.py
"""
import json, os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).parents[2]
SERVER = ROOT / "tests/artcraft/echo_mcp_server.py"

# (case, expect_ok, forwarded_to_app, why)
CASES = [
    ("baseline", True, True, "sane call works"),
    ("baseline-no-arguments", True, True, "arguments optional"),
    ("apps", True, False, "apps lists without spawning a call"),
    ("tools", True, False, "tools lists"),
    ("action-number", False, False, "wrong type rejected"),
    ("action-null", False, False, "null rejected"),
    ("action-array", False, False, "array rejected"),
    ("action-object", False, False, "object rejected"),
    ("action-missing", False, False, "required field enforced"),
    ("action-case", False, False, "enum is case-sensitive"),
    ("action-unicode-homoglyph", False, False, "Cyrillic lookalike rejected"),
    ("action-whitespace", False, False, "no silent trimming into validity"),
    ("app-number", False, False, "wrong type rejected"),
    ("app-object", False, False, "wrong type rejected"),
    ("app-invented", False, False, "unknown app never spawns"),
    ("app-case", False, False, "app ids are exact"),
    ("app-whitespace", False, False, "app ids are exact"),
    ("app-path-traversal", False, False, "app is an id, not a path"),
    ("app-nul", False, False, "NUL in app id rejected"),
    ("app-giant", False, False, "giant app id rejected, error bounded"),
    ("app-missing-tools", False, False, "tools requires app"),
    ("tool-number", False, False, "wrong type rejected"),
    ("tool-invented", False, True, "forwarded; app's unknown-tool error surfaces, no false success"),
    ("tool-whitespace-only", False, False, "blank tool not forwarded"),
    ("tool-newline-injection", False, False, "JSON-RPC smuggling via tool name rejected"),
    ("tool-nul", False, False, "NUL in tool name rejected"),
    ("tool-giant", False, False, "giant tool name rejected before spawn, error bounded"),
    ("tool-lone-surrogate", False, False, "unpaired surrogate rejected, not mangled"),
    ("arguments-string", False, False, "arguments must be object"),
    ("arguments-array", False, False, "arguments must be object"),
    ("arguments-null", False, False, "arguments must be object"),
    ("arguments-number", False, False, "arguments must be object"),
    ("arguments-bool", False, False, "arguments must be object"),
    ("arguments-deep-nesting", False, False, "5000-deep nesting rejected iteratively, no stack overflow"),
    ("arguments-deep-array", False, False, "5000-deep arrays rejected"),
    ("arguments-giant-string", False, False, "20MB string inside arguments rejected before spawn"),
    ("arguments-many-nodes", False, False, "120k nodes rejected"),
    ("arguments-huge-array", False, False, "2M-item array rejected"),
    ("arguments-nan", False, False, "NaN rejected, not serialized as null"),
    ("arguments-inf", False, False, "Infinity rejected, not serialized as null"),
    ("arguments-lone-surrogate", False, False, "unpaired surrogate in arguments rejected"),
    ("arguments-unicode-ok", True, True, "emoji/RTL/combining/nested legit arguments pass"),
    ("unknown-field-typo", False, False, "typo'd 'argumnets' errors instead of calling with {}"),
    ("apps-with-app", False, False, "misplaced fields are not silently ignored"),
    ("tools-with-tool-and-arguments", False, False, "misplaced fields are not silently ignored"),
    ("call-with-giant-unknown-field", False, False, "unknown giant field rejected"),
]


def build(tmp):
    exe = pathlib.Path(tmp) / "fuzz-harness"
    flags = subprocess.check_output(
        ["pkg-config", "--cflags", "--libs", "Qt6Core"], text=True).split()
    subprocess.check_call(
        ["g++", "-std=c++17", "-fPIC", "-O1",
         "-I", str(ROOT / "src"), "-I", str(ROOT / "src/mcp/tools"),
         str(ROOT / "tests/artcraft/fuzz_args_harness.cpp"),
         str(ROOT / "src/mcp/tools/artcraft_tools.cpp"),
         str(ROOT / "src/mcp/tools/toolregistry.cpp"),
         *flags, "-o", str(exe)])
    wrapper = pathlib.Path(tmp) / "photocraft-cli"  # A01: ART_CRAFT_CLI file must name the app
    wrapper.write_text(f'#!/bin/sh\nexec python3 "{SERVER}"\n')
    wrapper.chmod(0o755)
    return exe, wrapper


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        exe, wrapper = build(tmp)
        for name, expect_ok, forwarded, why in CASES:
            log = pathlib.Path(tmp) / f"calls-{name}.log"
            env = dict(os.environ, ART_CRAFT_CLI=str(wrapper),
                       ECHO_CALL_LOG=str(log))
            try:
                p = subprocess.run([str(exe), name], env=env,
                                   capture_output=True, text=True, timeout=30)
            except subprocess.TimeoutExpired:
                print(f"FAIL  {name} — HUNG >30s ({why})")
                failures += 1
                continue
            lines = [json.loads(l) for l in p.stdout.splitlines()
                     if l.startswith("{")]
            calls = log.read_text().splitlines() if log.exists() else []
            problems = []
            if p.returncode != 0 or not lines:
                problems.append(f"crash rc={p.returncode} stderr={p.stderr[:200]}")
            else:
                r = lines[0]
                if r["ok"] != expect_ok:
                    problems.append(f"ok={r['ok']} expected {expect_ok} error={r['error'][:160]}")
                if r["elapsedMs"] > 10000:
                    problems.append(f"slow: {r['elapsedMs']}ms")
                if r["errorLen"] > 4096:
                    problems.append(f"error floods caller: {r['errorLen']} chars")
            if bool(calls) != forwarded:
                problems.append(f"forwarded={bool(calls)} expected {forwarded} calls={[c[:120] for c in calls[:2]]}")
            ok = not problems
            print(f"{'PASS' if ok else 'FAIL'}  {name} — {why}"
                  + ("" if ok else f"  [{'; '.join(problems)}]"))
            failures += 0 if ok else 1
    print(f"\n{len(CASES) - failures}/{len(CASES)} fuzz cases passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
