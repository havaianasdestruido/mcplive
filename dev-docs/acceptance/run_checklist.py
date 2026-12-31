# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#!/usr/bin/env python3
"""Validate the acceptance matrix and render a sign-off report.

Stdlib only. Results file: {"A1-linux": "pass", ...} with values
pass|fail|blocked|skip. Any P0 not "pass" (including missing) fails
the gate with exit 1. Usage:
  run_checklist.py --validate | --self-test
  run_checklist.py --results resultados.json [--out sign-off.md]
"""
import argparse, json, pathlib, sys

HERE = pathlib.Path(__file__).parent
OSES = {"linux", "windows", "macos"}
VALUES = {"pass", "fail", "blocked", "skip"}

def load_matrix(path=HERE / "matrix.json"):
    return json.loads(pathlib.Path(path).read_text("utf-8"))

def validate(matrix):
    errs = []
    if matrix.get("schema") != "mcplive/acceptance-matrix/1":
        errs.append("unknown schema")
    seen = set()
    for c in matrix.get("cases", []):
        if c["id"] in seen:
            errs.append(f"duplicate case {c['id']}")
        seen.add(c["id"])
        if c.get("priority") not in ("P0", "P1"):
            errs.append(f"{c['id']}: bad priority")
        if not c.get("os") or not set(c["os"]) <= OSES:
            errs.append(f"{c['id']}: bad os list")
        for field in ("title", "expected"):
            if not c.get(field):
                errs.append(f"{c['id']}: missing {field}")
    if not seen:
        errs.append("no cases")
    return errs

def evaluate(matrix, results):
    rows, gate_fail = [], []
    for c in matrix["cases"]:
        for os_name in c["os"]:
            key = f"{c['id']}-{os_name}"
            value = results.get(key, "missing")
            if value not in VALUES and value != "missing":
                value = f"invalid:{value}"
            rows.append((key, c["priority"], c["title"], value))
            if c["priority"] == "P0" and value != "pass":
                gate_fail.append(key)
    unknown = set(results) - {r[0] for r in rows}
    return rows, gate_fail, sorted(unknown)

def render(rows, gate_fail, unknown):
    out = ["# Sign-off de aceite — MCPLive 2.0", "",
           "| Caso | Prioridade | Título | Resultado |",
           "|---|---|---|---|"]
    out += [f"| {k} | {p} | {t} | {v} |" for k, p, t, v in rows]
    if unknown:
        out += ["", f"Resultados desconhecidos (ignorados): {unknown}"]
    out += ["", ("**Portão: PASSOU** — todo P0 verde."
                 if not gate_fail else
                 f"**Portão: NÃO LANÇA** — P0 pendente/falho: {gate_fail}")]
    return "\n".join(out) + "\n"

def self_test():
    m = load_matrix()
    assert validate(m) == [], validate(m)
    full = {f"{c['id']}-{o}": "pass" for c in m["cases"] for o in c["os"]}
    assert evaluate(m, full)[1] == []
    full["A3-windows"] = "fail"
    assert evaluate(m, full)[1] == ["A3-windows"]
    del full["A1-linux"]
    assert "A1-linux" in evaluate(m, full)[1]
    assert validate({"schema": "x", "cases": []})
    print(f"self-test ok: {len(m['cases'])} cases, gate logic verified")

if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--validate", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--results")
    ap.add_argument("--out")
    a = ap.parse_args()
    if a.self_test:
        self_test(); sys.exit(0)
    matrix = load_matrix()
    errs = validate(matrix)
    if errs:
        print("\n".join("INVALID: " + e for e in errs)); sys.exit(1)
    if a.validate and not a.results:
        n = sum(len(c["os"]) for c in matrix["cases"])
        print(f"matrix ok: {len(matrix['cases'])} cases, {n} case/OS rows")
        sys.exit(0)
    if not a.results:
        ap.print_help(); sys.exit(2)
    results = json.loads(pathlib.Path(a.results).read_text("utf-8"))
    rows, gate_fail, unknown = evaluate(matrix, results)
    report = render(rows, gate_fail, unknown)
    if a.out:
        pathlib.Path(a.out).write_text(report, "utf-8")
    print(report)
    sys.exit(1 if gate_fail else 0)
