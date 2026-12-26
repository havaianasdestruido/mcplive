#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Self-test for harness.py against the bundled mock server.

Proves three things without the C++ binary:
1. harness + mock pass all golden cases (exit 0);
2. a server that pollutes stdout with a non-JSON line FAILS the
   harness (exit 1, pollution reported) -- the anti-qDebug test;
3. a server that answers with wrong ids FAILS the harness (exit 1).

Run: python3 tests/mcp/selftest.py   (exit 0 == all as expected)
"""

import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


def run_harness(extra_mock_args):
    command = [
        sys.executable, str(HERE / "harness.py"), "--",
        sys.executable, str(HERE / "mock_server.py"), *extra_mock_args,
    ]
    proc = subprocess.run(command, capture_output=True, text=True, timeout=120)
    return proc.returncode, proc.stdout + proc.stderr


def main():
    checks = [
        ("mock passes all golden cases", [], 0, None),
        ("stdout pollution is caught", ["--pollute"], 1, "stdout pollution"),
        ("wrong response id is caught", ["--bad-id"], 1, "id not echoed"),
    ]
    failures = 0
    for name, mock_args, want_code, want_text in checks:
        code, output = run_harness(mock_args)
        ok = code == want_code and (want_text is None or want_text in output)
        print(f"{'PASS' if ok else 'FAIL'} selftest: {name} "
              f"(harness exit {code}, expected {want_code})")
        if not ok:
            failures += 1
            print(output)
    if failures:
        print(f"selftest: {failures} check(s) failed")
        return 1
    print("selftest: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
