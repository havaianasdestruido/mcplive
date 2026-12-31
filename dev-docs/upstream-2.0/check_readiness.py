# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#!/usr/bin/env python3
"""Report upstream-proposal readiness gates. Stdlib only.

Exit 0 only when every gate is "done" WITH an evidence link.
Today it is expected to exit 1: that is the gate working, not a bug.
Usage: check_readiness.py [readiness.json] | --self-test
"""
import json, pathlib, sys

def evaluate(data):
    problems, open_gates = [], []
    if data.get("schema") != "mcplive/upstream-readiness/1":
        problems.append("unknown schema")
    seen = set()
    for g in data.get("gates", []):
        if g["id"] in seen:
            problems.append(f"duplicate gate {g['id']}")
        seen.add(g["id"])
        if g["status"] not in ("open", "done"):
            problems.append(f"{g['id']}: bad status {g['status']!r}")
        elif g["status"] == "done" and not g.get("evidence"):
            problems.append(f"{g['id']}: done without evidence")
        elif g["status"] == "open":
            open_gates.append(g)
    if not seen:
        problems.append("no gates")
    return problems, open_gates

def self_test():
    ok = {"schema": "mcplive/upstream-readiness/1",
          "gates": [{"id": "A1", "status": "done", "evidence": "x"}]}
    assert evaluate(ok) == ([], [])
    bad = {"schema": "mcplive/upstream-readiness/1",
           "gates": [{"id": "A1", "status": "done", "evidence": None},
                     {"id": "A1", "status": "open", "evidence": None}]}
    problems, open_gates = evaluate(bad)
    assert len(problems) == 2 and len(open_gates) == 1, (problems, open_gates)
    print("self-test ok")

if __name__ == "__main__":
    if sys.argv[1:] == ["--self-test"]:
        self_test(); sys.exit(0)
    path = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else \
        pathlib.Path(__file__).with_name("readiness.json")
    problems, open_gates = evaluate(json.loads(path.read_text("utf-8")))
    for p in problems:
        print("INVALID:", p)
    for g in open_gates:
        print(f"OPEN {g['id']} [{g['section']}] {g['title']}")
    ready = not problems and not open_gates
    print("READY to propose" if ready else
          f"NOT READY: {len(open_gates)} gate(s) open")
    sys.exit(0 if ready else 1)
