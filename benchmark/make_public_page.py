#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Gera a página pública de benchmark (Fase 20) a partir de benchmark/results/*.json.
Uso: python3 benchmark/make_public_page.py [dir_resultados] [saida.html]
Sem resultados reais, gera página dizendo isso — nunca inventa número."""
import html, json, pathlib, sys
src = pathlib.Path(sys.argv[1]) if len(sys.argv)>1 else pathlib.Path(__file__).parent/"results"
out = pathlib.Path(sys.argv[2]) if len(sys.argv)>2 else pathlib.Path("benchmark.html")
files = sorted(src.glob("*.json")) if src.is_dir() else []
rows=[]
for f in files:
    d=json.loads(f.read_text()); env=d["environment"]
    for m in d["measurements"]:
        prev=m.get("previous_median")
        delta="—" if not prev else f"{(prev-m['median'])/prev*100:+.1f}%"
        rows.append("<tr>"+"".join(f"<td>{html.escape(str(c))}</td>" for c in
            [d["version"],d["date"],m["name"],f"{m['median']} {m['unit']}",delta,f"{env['os']} · {env['cpu']} · {env['ram_gb']} GB"])+"</tr>")
body=("<table><tr><th>Versão</th><th>Data</th><th>Medição</th><th>Mediana</th><th>vs anterior</th><th>Ambiente</th></tr>"+"".join(rows)+"</table>") if rows else "<p>Ainda não há medições publicadas. Esta página passa a mostrar números quando houver resultado real por release (ver public-benchmark.md).</p>"
out.write_text(f"<!DOCTYPE html>\n<html lang=\"pt-BR\"><head><meta charset=\"utf-8\"><title>MCPLive — benchmark</title></head><body><h1>Benchmark público</h1><p>Detector de regressão entre releases, não promessa de desempenho na sua máquina.</p>{body}</body></html>\n")
print(f"{out}: {len(rows)} medições de {len(files)} arquivo(s)")
