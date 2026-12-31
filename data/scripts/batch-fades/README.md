<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Fades em lote (`batch-fades`)

Aplica fade in/out de áudio e/ou vídeo em vários clips de uma vez, sem IA. Seletor nativo escolhe os clips, parâmetros um por vez, confirmação final; clips curtos são pulados ou têm o fade reduzido com aviso, nunca quebram o lote.

Applet utilitário da **Fase 22** (sem IA): matemática/ffmpeg puro, no
mesmo contrato dos scripts da Fase 18 — plano JSON em dry-run, quem
aplica é o runner do editor ou o MCP, num passo de undo nomeado.

## Fluxo

1. **Seletor nativo** — o host entrega os clips selecionados (`--clips-json` com `clip_id`/`duration_frames`, `start_frame` opcional para ordenar as bordas) e o fps do projeto (`--fps`).
2. **Parâmetros um por vez** — o wizard pergunta um parâmetro por tela,
   na ordem do `manifest.json` (`python3 script.py --wizard` lista os
   passos; a GUI/MCP usam a mesma ordem e os mesmos nomes).
3. **Confirmação final** — a última tela mostra resumo, avisos e o que
   será aplicado. O plano traz um `confirm_token` (hash do plano):
   aplicar exige esse token, então confirmar um plano e executar outro
   (parâmetro mudado no meio) é recusado.

## Uso pela CLI

```bash
python3 script.py --clips-json selecao.json --fade-in-s 0.5 --fade-out-s 0.5
python3 script.py --clips-json selecao.json --only-edges --fade-in-s 1 --fade-out-s 2
python3 script.py --wizard      # passos do wizard
python3 script.py --self-test   # teste sintético
python3 -m unittest test_batch_fades -v
```

## Parâmetros

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `fade_in_s` | `0.5` | Duração da entrada suave de cada clip, em segundos. 0 = sem fade in (remove o existente ao aplicar). Convertido para frames com o fps do projeto. |
| `fade_out_s` | `0.5` | Duração da saída suave de cada clip, em segundos. 0 = sem fade out. Se in+out passar da duração do clip, o plano reduz proporcionalmente e avisa. |
| `apply_to` | `both` | audio: audio_edit set_fade. video: efeitos fade_from_black/fade_to_black. both: os dois (o clássico de lote para vídeo narrado). |
| `skip_shorter_than_s` | `1.0` | Clips mais curtos que isto são pulados (fade comeria o clip inteiro). 0 = aplica em todos. Pulados aparecem no plano com o motivo. |
| `only_edges` | `False` | Ligado: fade in só no primeiro clip da seleção (por posição) e fade out só no último — abertura/fechamento do vídeo, sem fade em cada corte. Desligado: todos ganham in+out. |

## Saída

Plano JSON (`applied: false` no dry-run) com `summary`, `warnings`,
`confirm_token`, `wizard` e `mcp_equivalent` — por clip, `fade_in_frames`/`fade_out_frames` finais, clips pulados com motivo e as chamadas `audio_edit set_fade` / `effect_edit add fade_*` prontas.
