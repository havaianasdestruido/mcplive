<!-- SPDX-FileCopyrightText: 2026 mcplive contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->

# Cortar silêncios (`cut-silences`)

Script pronto da Fase 18 (scripts Python dentro do editor): detecta os
silêncios de um clip e monta o **plano de cortes** — quanto tirar, onde,
e o que sobra. A detecção é do filtro `silencedetect` do ffmpeg; o
script só usa a biblioteca padrão do Python.

Ele **não edita a timeline sozinho** (dry-run por desenho): emite um
plano JSON e quem aplica é o runner do editor, num passo de undo
nomeado, ou a tool MCP `edit_workflow` (`action=remove_silences`) — o
plano já traz os argumentos prontos em `mcp_equivalent`. Humano e
agente usam os mesmos parâmetros e os mesmos números.

## Como rodar

```sh
# padrão: limiar -40 dB, silêncio mínimo 0,5s, respiro de 80ms de cada lado
python3 script.py clip.mp4 --dry-run

# sala com ruído de fundo: limiar mais alto, mais respiro antes da fala
python3 script.py clip.mp4 --threshold-db -30 --min-silence 0.4 \
    --padding-before 0.15 --padding-after 0.05 --fps 30

# corte seco: sem respiro nenhum, ritmo máximo
python3 script.py clip.mp4 --hard-cut --min-silence 0.3

# clip já trimado na timeline: só a janela [12s, 48s] do fonte
python3 script.py clip.mp4 --source-in 12 --source-out 48

# teste sintético (tom + silêncio gerados na hora, confere os cortes)
python3 script.py --self-test
```

Como biblioteca, para o runner dentro do editor:

```python
from script import CutSilencesParams, build_plan

plan = build_plan("/caminho/clip.mp4",
                  CutSilencesParams(threshold_db=-38, padding_before=0.1))
for cut in plan["cuts"]:
    print(cut["start_seconds"], cut["end_seconds"], cut["start_frame"])
```

Requer `ffmpeg` e `ffprobe` no PATH. Sem eles, o erro diz o que
instalar — nenhum plano é inventado.

## Parâmetros

Todos espelhados em `manifest.json` (tipo, faixa, padrão, rótulo
pt-BR/en) para a UI montar o formulário sem ler o código.

| Parâmetro | CLI | Padrão | O que faz |
|---|---|---|---|
| `threshold_db` | `--threshold-db` | `-40` dB | **Limiar de detecção.** Abaixo dele é silêncio. Mais alto (ex.: `-30`) pega pausas com ruído de sala; mais baixo (ex.: `-55`) só silêncio quase digital. Faixa `[-90, 0]`, igual ao `noise_db` do `edit_workflow`. |
| `min_silence` | `--min-silence` | `0.5` s | Duração mínima para o silêncio valer corte. Pausa curta de respiração fica fora. |
| `padding_before` | `--padding-before` | `0.08` s | **Respiro antes da fala voltar** (fim da pausa). Protege o ataque da palavra. |
| `padding_after` | `--padding-after` | `0.08` s | **Respiro depois da fala acabar** (começo da pausa). Protege cauda/reverb. |
| `hard_cut` | `--hard-cut` | `false` | **Corte seco:** zera os dois respiros, ganha de `padding_*`. Ritmo máximo, join pode ficar abrupto. |
| `min_keep` | `--min-keep` | `0` s | Ilha de som entre dois cortes menor que isto é absorvida pelo corte (não picota a fala). `0` desliga. |
| `fps` | `--fps` | `25` | Só converte segundos → frames inteiros (`round(s × fps)`, igual ao `edit_workflow`). |
| `source_in` / `source_out` | `--source-in` / `--source-out` | `0` / fim | Janela do arquivo-fonte para clip trimado. Tempos do plano seguem em segundos do fonte. |
| `dry_run` | `--dry-run` | `true` | Só plano, `applied: false`. Aplicar é do runner/MCP. |

`--padding X` é atalho para respiro simétrico
(`--padding-before X --padding-after X`); os específicos ganham dele.

Detalhes de borda:

- Silêncio no **começo** do arquivo corta desde o início (só sobra o
  respiro antes da fala); silêncio no **fim** corta até o fim (só sobra
  o respiro depois da fala). Respiro só existe do lado onde há fala.
- Silêncio que o respiro cobre inteiro **não vira corte** — e o plano
  avisa em `warnings`, dizendo como forçar (diminuir respiro/`hard_cut`).
- Nenhum corte no plano também gera `warnings` ensinando o ajuste
  (subir `threshold_db`, baixar `min_silence`).

## Saída: o plano JSON

```jsonc
{
  "schema_version": 1,
  "script": "cut-silences",
  "dry_run": true,
  "applied": false,
  "input": "clip.mp4",
  "duration_seconds": 6.5,
  "window": {"start_seconds": 0.0, "end_seconds": 6.5, "duration_seconds": 6.5},
  "params": {"threshold_db": -40.0, "min_silence": 0.5,
             "padding_before": 0.1, "padding_after": 0.1, "hard_cut": false,
             "effective_padding_before": 0.1, "effective_padding_after": 0.1, "…": "…"},
  "detected_silences": [
    {"start_seconds": 1.0, "end_seconds": 3.0, "duration_seconds": 2.0,
     "start_frame": 25, "end_frame": 75}
  ],
  "cuts": [          // silêncios já encolhidos pelo respiro: é o que sai
    {"start_seconds": 1.1, "end_seconds": 2.9, "duration_seconds": 1.8,
     "start_frame": 28, "end_frame": 73}
  ],
  "keep_segments": [ // o que fica, na ordem
    {"start_seconds": 0.0, "end_seconds": 1.1, "…": "…"}
  ],
  "totals": {"cut_count": 1, "removed_seconds": 1.8,
             "kept_seconds": 4.7, "removed_frames": 45},
  "mcp_equivalent": {
    "tool": "edit_workflow",
    "arguments": {"action": "remove_silences", "dry_run": true,
                  "silence_ranges": [{"from": 28, "to": 73}],
                  "padding_frames": 0},
    "note": "…"
  },
  "warnings": []
}
```

Segundos do arquivo-fonte são a fonte da verdade; frames são derivados
no `fps` dado. `mcp_equivalent.silence_ranges` já vem **com o respiro
aplicado** (`padding_frames: 0`) porque o `edit_workflow` só tem
respiro simétrico — assim respiro assimétrico sobrevive à ida ao MCP.
O runner soma a posição do clip na timeline e subtrai o in-point antes
de aplicar (mesma conta do `detectSilences` em
`src/mcp/tools/workflow_tools.cpp`).

Erros saem como JSON em stderr com código de saída próprio:
`2` parâmetro inválido, `3` ffmpeg/ffprobe ausente ou falhou,
`4` mídia sem áudio/ilegível/inexistente. A mensagem sempre ensina o
próximo passo.

## Teste

`python3 script.py --self-test` gera um WAV sintético
(tom 1s + silêncio 2s + tom 1s + silêncio 1,5s + tom 1s = 6,5s) e
confere, com tolerância de 0,05s:

- respiro 0,1s de cada lado → cortes `[1.1, 2.9]` e `[4.1, 5.4]`
  (remove 3,1s);
- corte seco → cortes `[1.0, 3.0]` e `[4.0, 5.5]` (remove 3,5s).

## Limites honestos

- `silencedetect` é limiar de amplitude: música baixa, sussurro ou
  ruído constante acima do limiar contam como "fala". Ajuste
  `threshold_db` por material; não há VAD/IA aqui.
- O plano é sobre **um arquivo-fonte**. Sincronia A/V e ripple nas
  outras tracks são responsabilidade de quem aplica
  (`ripple_all_tracks` no `edit_workflow`).
- Detecção roda no arquivo inteiro mesmo com janela
  `source_in/source_out` (a janela só filtra os cortes) — simples e
  correto; otimizar com `-ss` fica para quando doer.
