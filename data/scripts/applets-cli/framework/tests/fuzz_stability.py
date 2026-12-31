#!/usr/bin/env python3
"""Seeded argument fuzz for the applet framework (a03 stability).

Usage: python3 tests/fuzz_stability.py [--cases N] [--seed S]

Generates random and mutated argv for examples/trim_clip.py, runs each
in-process with a hard per-case alarm, and asserts the contract invariants:
documented exit code, no traceback, and -- whenever --json was really
passed (before any '--') -- exactly one strict-JSON envelope on stdout
whose ok/error/mode/version fields agree with the exit code.

Inputs are nonexistent/dry-run oriented so the fuzz never overwrites
anything real; picker is disabled, MCP points at the fake server or a
missing binary with a short timeout.
"""
from __future__ import annotations

import argparse
import contextlib
import io
import json
import os
import random
import signal
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "examples"))

os.environ["MCPLIVE_PICKER"] = "none"
os.environ.pop("MCPLIVE_MCP_COMMAND", None)
os.environ.pop("MCPLIVE_APPLET_DEBUG", None)

from trim_clip import SPEC  # noqa: E402
from mcplive_applet import run_applet  # noqa: E402

DOCUMENTED_EXITS = {0, 1, 2, 3, 4, 5, 6, 7, 130}
FAKE_MCP = f"{sys.executable} {ROOT / 'tests' / 'fake_mcp_server.py'}"


class _CaseTimeout(BaseException):
    pass


def _alarm(signum, frame):
    raise _CaseTimeout()


def json_requested(argv):
    for token in argv:
        if token == "--":
            return False
        if token == "--json" or token.startswith("--json="):
            return True
    return False


def check_case(argv, tmp):
    out, err = io.StringIO(), io.StringIO()
    old_stdin = sys.stdin
    sys.stdin = io.StringIO("n\n")
    signal.setitimer(signal.ITIMER_REAL, 30)
    try:
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = run_applet(SPEC, list(argv))
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        sys.stdin = old_stdin
    stdout, stderr = out.getvalue(), err.getvalue()
    assert rc in DOCUMENTED_EXITS, f"undocumented exit {rc} for {argv}"
    assert "Traceback" not in stderr, f"traceback for {argv}: {stderr}"
    assert "Traceback" not in stdout, f"traceback on stdout for {argv}"
    if json_requested(argv):
        def reject(value):
            raise AssertionError(f"non-strict JSON {value} for {argv}")
        env = json.loads(stdout, parse_constant=reject)
        assert set(env) == {"ok", "applet", "version", "mode", "result",
                            "error", "duration_ms"}, (argv, env)
        assert env["applet"] == "trim-clip" and env["version"] == "1.0.0"
        assert env["mode"] in ("mcp", "ffmpeg"), (argv, env)
        assert env["ok"] == (rc == 0), (argv, rc, env)
        if env["ok"]:
            assert env["error"] is None and isinstance(env["result"], dict)
        else:
            assert env["result"] is None
            assert env["error"]["exit_code"] == rc, (argv, rc, env)
            assert env["error"]["code"] and env["error"]["message"]
    return rc


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cases", type=int, default=800)
    parser.add_argument("--seed", type=int, default=20261230)
    args = parser.parse_args()
    rng = random.Random(args.seed)
    signal.signal(signal.SIGALRM, _alarm)

    with tempfile.TemporaryDirectory() as tmp:
        src = str(Path(tmp) / "in.mp4")
        subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error",
                        "-f", "lavfi", "-i",
                        "testsrc=duration=2:size=160x120:rate=10",
                        "-y", src], check=True)
        out = str(Path(tmp) / "out.mp4")
        missing = str(Path(tmp) / "missing.mp4")
        tokens = [
            src, missing, out, tmp, "", "-", "--", "x.mp4", "-dash.mp4",
            "--json", "--json=true", "--jso", "--dry-run", "--yes", "-y",
            "--confirm", "--overwrite", "--quiet", "-q", "--pick-input",
            "--reencode", "--bogus", "--mode", "auto", "mcp", "ffmpeg",
            "--mode=mcp", "--mode=ffmpeg", "--mode=bogus",
            "--mcp-command", FAKE_MCP, "/nonexistent/mcplive --mcp-stdio",
            "'unclosed", "", "--mcp-timeout", "0.3", "0", "-1", "nan",
            "--start", "0", "0.5", "1:30", "nan", "inf", "-5", "abc",
            "--duration", "0.5", "0", "1_0", "--end", "1", "0",
            "--mcp-tool", "trim_clip", "fail", "--ffmpeg", "ffmpeg",
            "/nonexistent/ffmpeg", "--ffprobe", "/nonexistent/ffprobe",
            "--start=1", "--duration=0.5", "1:2:3:4", "9" * 50,
        ]
        valid = [src, out, "--duration", "0.5", "--dry-run", "--json"]
        counts = Counter()
        for case in range(args.cases):
            if case % 3 == 2:  # structured: plausible argv, random options
                argv = [rng.choice((src, src, missing)),
                        rng.choice((out, out, tmp, missing + "/x.mp4"))]
                argv += rng.choice(([], ["--duration", "0.5"],
                                    ["--start", "0.5", "--end", "1"],
                                    ["--duration", "0.5", "--end", "1"],
                                    ["--start", "nan"]))
                argv += rng.choice(([], ["--mode", "ffmpeg"],
                                    ["--mode", "mcp", "--mcp-command", FAKE_MCP],
                                    ["--mode", "mcp"],
                                    ["--mode", "mcp", "--mcp-command",
                                     "/nonexistent/mcplive --mcp-stdio"],
                                    ["--mcp-tool", "fail", "--mode", "mcp",
                                     "--mcp-command", FAKE_MCP]))
                argv += rng.choice((["--dry-run"], ["--dry-run"],
                                    ["--dry-run"], ["--overwrite"], []))
                argv += rng.choice((["--json"], ["--json"], ["--yes"],
                                    ["--confirm"], []))
            elif case % 3 == 0:  # pure random argv
                argv = [rng.choice(tokens)
                        for _ in range(rng.randrange(0, 9))]
            else:  # mutated valid argv: delete/duplicate/replace/insert
                argv = list(valid)
                for _ in range(rng.randrange(1, 4)):
                    op = rng.choice(("delete", "duplicate", "replace",
                                     "insert", "swap"))
                    if op == "delete" and argv:
                        argv.pop(rng.randrange(len(argv)))
                    elif op == "duplicate" and argv:
                        argv.insert(rng.randrange(len(argv) + 1),
                                    rng.choice(argv))
                    elif op == "replace" and argv:
                        argv[rng.randrange(len(argv))] = rng.choice(tokens)
                    elif op == "insert":
                        argv.insert(rng.randrange(len(argv) + 1),
                                    rng.choice(tokens))
                    elif op == "swap" and len(argv) > 1:
                        i, j = rng.sample(range(len(argv)), 2)
                        argv[i], argv[j] = argv[j], argv[i]
            # Keep every case non-destructive and bounded: the only real
            # input is src, outputs stay inside tmp, and --overwrite can
            # only ever replace tmp/out.mp4 (never src: it is not an
            # output token unless mutation duplicated it into OUTPUT
            # position, which the same-file guard now refuses).
            try:
                rc = check_case(argv, tmp)
            except _CaseTimeout:
                raise AssertionError(f"case {case} hung >30s: {argv}")
            counts[rc] += 1
    print(f"fuzz OK: {args.cases} cases, seed={args.seed}, "
          f"exit codes {dict(sorted(counts.items()))}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
