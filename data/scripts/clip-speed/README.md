<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Velocidade dos clips (`clip-speed`)

Muda a velocidade de um ou vários clips sem IA: fator direto, duração alvo por clip ou encaixe do total. Seletor nativo escolhe os clips, parâmetros um por vez, confirmação final; o plano traz as chamadas clip_edit (timeline_batch) e o impacto em frames antes de aplicar.

Applet utilitário da **Fase 22** (sem IA): matemática/ffmpeg puro, no
mesmo contrato dos scripts da Fase 18 — plano JSON em dry-run, quem
aplica é o runner do editor ou o MCP, num passo de undo nomeado.

## Fluxo

1. **Seletor nativo** — o host entrega os clips selecionados (`--clips-json` com `clip_id`/`duration_frames`, `start_frame`/`track_id` opcionais para detectar colisão) e o fps do projeto (`--fps`).
2. **Parâmetros um por vez** — o wizard pergunta um parâmetro por tela,
   na ordem do `manifest.json` (`python3 script.py --wizard` lista os
   passos; a GUI/MCP usam a mesma ordem e os mesmos nomes).
3. **Confirmação final** — a última tela mostra resumo, avisos e o que
   será aplicado. O plano traz um `confirm_token` (hash do plano):
   aplicar exige esse token, então confirmar um plano e executar outro
   (parâmetro mudado no meio) é recusado.

## Uso pela CLI

```bash
python3 script.py --clips-json selecao.json --factor 2
python3 script.py --clips-json selecao.json --mode fit-total --target-duration-s 25
python3 script.py --wizard      # passos do wizard
python3 script.py --self-test   # teste sintético
python3 -m unittest test_clip_speed -v
```

## Parâmetros

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `mode` | `factor` | factor: multiplicador direto (2 = dobro, 0.5 = metade). target-duration: você diz a duração final e o fator é calculado por clip. fit-total: o conjunto inteiro deve caber no total alvo (fator único). |
| `factor` | `2.0` | Multiplicador no modo factor: 1 = normal, 2 = dobro (metade da duração), 0.5 = câmera lenta. Negativo = reverso (só modo factor, com aviso). Mesma faixa do clip_edit: [-100, 100] sem zero. |
| `target_duration_s` | `15.0` | No modo target-duration: duração final de cada clip. No fit-total: soma final de todos. O fator resultante é limitado a [0.05, 20] com aviso se estourar. |
| `pitch_compensate` | `True` | Mantém o tom da voz ao acelerar/desacelerar (clip_edit pitch_compensate). Desligado = voz de esquilo/grave, efeito clássico de meme. |
| `change_duration` | `True` | Ligado: o clip encurta/alonga mantendo o trecho-fonte (pode colidir com o vizinho — o plano avisa). Desligado: duração na timeline fixa, o trecho-fonte muda. |

## Saída

Plano JSON (`applied: false` no dry-run) com `summary`, `warnings`,
`confirm_token`, `wizard` e `mcp_equivalent` — por clip, fator e duração nova em frames/segundos, delta total e o `timeline_batch` de `clip_edit` pronto.
