<!-- SPDX-FileCopyrightText: 2026 mcplive contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->

# Cortar no beat (`cut-on-beat`)

Script pronto da Fase 18 (scripts Python dentro do editor): detecta os
beats da música de um clip e monta o **plano de pontos de corte** —
cortar a cada N beats, alinhar no tempo forte, antecipar o corte um
tiquinho. É o clássico "montagem no ritmo" sem caçar batida na waveform
na mão.

O script **nunca edita a timeline**: emite um plano JSON (dry-run,
`applied: false`). Quem aplica é o runner do editor — um passo de undo
nomeado, um split por ponto — ou um agente via MCP, com os mesmos
parâmetros e os frames já prontos no plano.

## Como detecta (e o limite honesto)

Mesma detecção da tool MCP `media_analyze` (`action=beats`), de propósito,
para script e MCP concordarem nos mesmos beats:

1. ffmpeg decodifica o áudio mono a 8 kHz (s16le);
2. RMS por janela de 10 ms;
3. um **beat** é uma janela cujo RMS salta ≥ `sensitivity`× sobre a
   janela anterior, passa do piso `min_level` e respeita `min_beat_gap`
   desde o beat anterior.

Isso acha **batidas percussivas** (bumbo, caixa, palma, ataque de nota),
não uma grade musical de tempo. Consequências práticas:

- fala e efeitos sonoros geram falso positivo — rode no clip da música,
  não no da voz;
- música suave/legato (cordas, piano macio) pode escapar — baixe
  `sensitivity` para ~1.4 e/ou `min_level`;
- subdivisões (colcheias) podem ser detectadas junto — o `tempo.bpm` do
  plano sai múltiplo do tempo musical; compense com `every_n_beats`.

O plano repete esse aviso em `precision` e gera `warnings` acionáveis
quando nada é detectado ou cortes são descartados.

## Uso

Linha de comando:

```sh
python3 script.py musica.mp3 --dry-run
python3 script.py clip.mp4 --every-n-beats 4 --fps 30        # 1 corte/compasso 4/4
python3 script.py clip.mp4 --sensitivity 1.5 --cut-offset -0.04
python3 script.py clip.mp4 --source-in 12.5 --source-out 40   # janela do clip trimado
python3 script.py --self-test                                 # teste sintético
```

Como biblioteca (runner dentro do editor / MCP):

```python
from script import CutOnBeatParams, build_plan
plan = build_plan("/caminho/clip.mp4", CutOnBeatParams(every_n_beats=2, fps=30))
```

Requer `ffmpeg` e `ffprobe` no PATH; o resto é só biblioteca padrão do
Python 3. Sem eles, o erro ensina o que instalar — nunca um plano
inventado.

## Parâmetros

Os mesmos 12 do `manifest.json` (a UI de parâmetros e o MCP leem de lá;
rótulos e descrições em pt-BR e en).

| Parâmetro | CLI | Padrão | O que faz |
|---|---|---|---|
| `sensitivity` | `--sensitivity` | 2.0 | Salto de RMS (×) para contar onset, faixa [1.1, 10]. Menor = mais beats. Mesmo nome/faixa/default do `media_analyze`. |
| `min_level` | `--min-level` | 0.02 | Piso absoluto de RMS do onset (≈ −34 dBFS). Baixe p/ música quieta. |
| `min_beat_gap` | `--min-beat-gap` | 0.15 s | Gap mínimo entre beats; evita uma batida virar vários onsets. |
| `every_n_beats` | `--every-n-beats` | 1 | Corta a cada N beats: 2 = meio-tempo, 4 = compasso 4/4. |
| `start_beat` | `--start-beat` | 0 | Índice do primeiro beat que vira corte (alinhar no tempo forte). Conta dentro da janela. |
| `min_segment` | `--min-segment` | 0.2 s | Descarta corte que criaria segmento menor que isto (inclusive primeiro/último), com aviso. |
| `cut_offset` | `--cut-offset` | 0.0 s | Desloca o corte vs. beat. Negativo antecipa (−0.03…−0.06 típico: parece mais no tempo). |
| `max_cuts` | `--max-cuts` | 0 | Teto de cortes no plano; 0 = sem teto. |
| `fps` | `--fps` | 25 | Só converte segundos → frames (`round(s × fps)`, igual ao MCP). |
| `source_in` | `--source-in` | 0.0 s | Início da janela no arquivo-fonte (clip trimado). |
| `source_out` | `--source-out` | fim | Fim da janela no fonte. Omitido = fim do arquivo. |
| `dry_run` | `--dry-run` | ligado | Só plano JSON, `applied: false`. Aplicar é do runner/MCP. |

## Formato do plano (JSON, `schema_version: 1`)

- `tempo`: `{bpm, median_interval_seconds, note}` pela mediana do
  intervalo entre beats (`null` com menos de 2 beats). Pode ser múltiplo
  do tempo musical se houver subdivisões — a nota avisa.
- `beats[]`: todos os onsets detectados — `index`, `seconds`, `frame`,
  `strength` (fator do salto de RMS), `level` (RMS da janela).
- `cut_points[]`: os cortes escolhidos — `seconds` (já com `cut_offset`),
  `frame`, e a origem: `beat_index`, `beat_seconds`, `strength`.
- `segments[]`: trechos resultantes entre janela/cortes —
  `start`/`end` em segundos do fonte, `start_frame`/`end_frame`,
  `duration`.
- `totals`: `{beats, cuts, segments}`.
- `warnings[]`: avisos ensinando o ajuste (nada detectado, corte
  descartado por `min_segment`, `max_cuts` atingido, `start_beat` além
  do último beat…).
- `mcp_equivalent`: detecção (`media_analyze` `action=beats` com a mesma
  `sensitivity`) e aplicação (`clip_split` por ponto, `split_frames`
  prontos). Ao aplicar num clip trimado, some a posição do clip na
  timeline e subtraia o in-point.
- `parameters`, `window`, `duration_seconds`, `precision`: eco completo
  do que foi pedido e do limite do método.

## Bordas e erros

- Beat cujo corte (com offset) cai fora da janela `[source_in,
  source_out)` não vira corte; dois cortes no mesmo frame: fica o
  primeiro, com aviso.
- Nenhum beat / nenhum corte não é erro: plano válido com `warnings`
  dizendo o que ajustar.
- Erros são JSON em stderr (`{"error": ..., "code": ...}`) com saída:
  **2** parâmetro inválido (fora da faixa, janela invertida/além da
  duração), **3** ffmpeg/ffprobe ausente ou falhou, **4** arquivo
  inexistente, ilegível ou sem stream de áudio.

## Teste sintético

```sh
python3 script.py --self-test
```

Gera um WAV na hora (8 batidas percussivas a cada 0,5 s a partir de
0,25 s = 120 BPM), roda o plano e confere: 8 beats detectados nos
tempos esperados (±20 ms), BPM ≈ 120, 8 cortes com `every_n_beats=1` e
4 com `every_n_beats=2` (exatamente os cortes pares). Sai com código
≠ 0 se qualquer conferência falhar.

## Instalação / integração (pendente, fora deste script)

Seguindo o padrão de `whisper/`/`automask/`, a integração adiciona
`add_subdirectory(cut-on-beat)` (ou INSTALL dos 3 arquivos) em
`data/scripts/CMakeLists.txt` instalando em
`${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/cut-on-beat`, e
registra o script no runner a partir do `manifest.json`. Este diretório
não altera nenhum arquivo existente.
