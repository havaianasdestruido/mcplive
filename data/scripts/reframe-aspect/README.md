<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Redimensionar / reframe (`reframe-aspect`)

Reenquadra para 16:9, 9:16 ou 1:1 sem IA: crop com foco manual, pad com barras ou blur-pad. Calcula retângulo de corte, transform para effect_edit set_transform e filtro ffmpeg equivalente. Seletor nativo, parâmetros um por vez, confirmação final.

Applet utilitário da **Fase 22** (sem IA): matemática/ffmpeg puro, no
mesmo contrato dos scripts da Fase 18 — plano JSON em dry-run, quem
aplica é o runner do editor ou o MCP, num passo de undo nomeado.

## Fluxo

1. **Seletor nativo** — o host entrega os clips selecionados (`--clips-json` com `clip_id`/`width`/`height`); na CLI também aceita `--input arquivo` ou `--source-width/--source-height`.
2. **Parâmetros um por vez** — o wizard pergunta um parâmetro por tela,
   na ordem do `manifest.json` (`python3 script.py --wizard` lista os
   passos; a GUI/MCP usam a mesma ordem e os mesmos nomes).
3. **Confirmação final** — a última tela mostra resumo, avisos e o que
   será aplicado. O plano traz um `confirm_token` (hash do plano):
   aplicar exige esse token, então confirmar um plano e executar outro
   (parâmetro mudado no meio) é recusado.

## Uso pela CLI

```bash
python3 script.py --clips-json selecao.json --target-aspect 9:16 --mode crop --focus-x 0.3
python3 script.py --input video.mp4 --target-aspect 1:1 --mode blur-pad
python3 script.py --wizard      # passos do wizard
python3 script.py --self-test   # teste sintético
python3 -m unittest test_reframe_aspect -v
```

## Parâmetros

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `target_aspect` | `9:16` | Proporção de saída: 16:9 (YouTube/TV), 9:16 (Reels/Shorts/TikTok) ou 1:1 (feed quadrado). |
| `mode` | `crop` | crop corta as bordas para preencher (sem barras, pode cortar sujeito); pad mantém tudo com barras pretas; blur-pad preenche as barras com o próprio vídeo desfocado e ampliado. |
| `output_height` | `1920` | Altura do quadro de saída; a largura sai da proporção (sempre par, exigência de codec). 1920 para 9:16 full HD vertical, 1080 para 16:9/1:1. |
| `focus_x` | `0.5` | Onde o corte crop ancora na horizontal: 0 = esquerda, 0.5 = centro, 1 = direita. Use para manter o sujeito no quadro sem IA — você aponta, o applet corta. |
| `focus_y` | `0.5` | Onde o corte crop ancora na vertical: 0 = topo (cabeças), 0.5 = centro, 1 = base (legendas queimadas). |
| `pad_color` | `#000000` | Cor das barras no modo pad, em #RRGGBB. Ignorada em crop/blur-pad. |

## Saída

Plano JSON (`applied: false` no dry-run) com `summary`, `warnings`,
`confirm_token`, `wizard` e `mcp_equivalent` — por clip, `crop_rect`/`fit_rect`, `transform` para `effect_edit set_transform` e o filtro ffmpeg equivalente.
