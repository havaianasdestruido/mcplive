<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Benchmark público por release (Fase 20)

Estado honesto: hoje existe só o benchmark interno de modelo
(`timelinemodelbenchmark`, manual, fora do CTest — ver `README.md` desta
pasta) e `compare.py` para comparar dois CSVs. **Não há número público
nenhum ainda**; esta fatia define formato e página, sem inventar resultado.

## O que publicar a cada release

1. **Modelo/timeline**: saída do `timelinemodelbenchmark` (CSV) da release
   e da anterior, comparadas com `compare.py` (speedup >1 = mais rápido).
2. **Render**: tempo de render de um projeto de referência versionado
   (mesma mídia, mesmo preset) + validação da saída (`render_validate`).
3. **Regressão visual**: frames de referência comparados no CI (Fase 16);
   a página linka o relatório do CI, não copia veredito à mão.
4. **Ambiente**: SO, CPU, RAM, GPU/driver, versão do MCPLive e do MLT —
   número sem ambiente não é comparável e não entra.

Formato de cada medição: `results.schema.json` (um JSON por release em
`benchmark/results/<versão>.json`, quando houver medição real). A página
estática é gerada por `make_public_page.py` a partir desses JSONs — sem
JavaScript, sem CDN, igual ao site (fatia a01). Sem arquivos de resultado,
a página diz exatamente isso em vez de mostrar tabela vazia fingindo dado.

## Regras de honestidade

- Mediana de ≥3 execuções, com dispersão; nunca o melhor run isolado.
- Regressão aparece na página com o mesmo destaque que melhoria.
- Benchmark não é promessa de desempenho na máquina do usuário; é
  detector de regressão entre releases, e a página diz isso.
