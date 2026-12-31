<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# auto-captions — legendas automáticas (Fase 18)

Script Python do editor que transcreve um clipe com **Whisper** e entrega:

1. um arquivo **`.srt`** pronto para importar como faixa de legenda;
2. um **plano JSON** (`*.plan.json`) com os segmentos normalizados
   (início/fim/texto/linhas), para o editor ou o MCP aplicarem a legenda
   sem precisar reparsear o SRT.

É o par "configurável e documentado" do script upstream
`data/scripts/whisper/whispertosrt.py`: mesmos backends, mas com
parâmetros nomeados, manifesto (`manifest.json`) para a UI/MCP montarem
o formulário, e um plano estruturado em vez de só o SRT.

## Backends (o primeiro utilizável vence)

| Ordem | Backend | Como detectar | Instalação |
|---|---|---|---|
| 1 | openai-whisper | módulo Python `whisper` | `pip install openai-whisper` (ou `data/scripts/whisper/requirements-whisper.txt`) |
| 2 | faster-whisper | módulo Python `faster_whisper` | `pip install faster-whisper` |
| 3 | whisper.cpp | `whisper-cli` no PATH + `--model-path ggml-*.bin` | instalar o whisper.cpp e baixar um modelo ggml |

Diagnóstico rápido:

```bash
python3 auto_captions.py --check
```

## Fallback honesto (sem Whisper instalado)

Sem nenhum backend utilizável o script **não inventa legenda**:

- grava o plano com `status: "blocked"`, o motivo e como instalar;
- **não cria** o `.srt`;
- sai com código **3**.

Um SRT vazio só nasce com `--allow-empty-srt` explícito (útil para
pipelines que exigem o arquivo existir), e o plano marca
`empty_srt_created: true` + aviso de que não há transcrição nele.
Se o backend existe mas falha (modelo corrompido, CUDA sem memória…),
o plano sai com `status: "error"` e código **4** — nunca um SRT falso.

## Uso

```bash
# básico: gera clip.srt + clip.plan.json ao lado da entrada
python3 auto_captions.py --input clip.mp4 --language pt

# modelo maior, linhas curtas estilo Shorts/Reels, offset de corte
python3 auto_captions.py --input entrevista.mkv --output entrevista.srt \
    --model small --max-line-width 32 --max-line-count 2 \
    --word-timestamps --offset 12.5

# whisper.cpp
python3 auto_captions.py --input clip.mp4 --backend whisper.cpp \
    --model-path ~/modelos/ggml-base.bin --language pt

# validar sem transcrever
python3 auto_captions.py --input clip.mp4 --dry-run
```

Também aceita o estilo `chave=valor` dos scripts upstream do editor:

```bash
python3 auto_captions.py input=clip.mp4 output=clip.srt model=base language=pt
```

Progresso é impresso como `NN%| mensagem` (convenção upstream), para a
barra de progresso do editor/MCP acompanhar.

## Parâmetros

Todos estão declarados, com tipo/padrão/descrição, em `manifest.json`
(fonte única para UI e MCP). Resumo:

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `input` | — (obrigatório) | áudio/vídeo a transcrever |
| `output` | `<input>.srt` | SRT de saída |
| `plan` | `<output>.plan.json` | plano JSON de saída |
| `model` | `base` | `tiny`…`large-v3`/`turbo`; maior = mais preciso/lento |
| `model_path` | — | `ggml-*.bin` (só whisper.cpp) |
| `language` | detectar | ex.: `pt`, `en` |
| `task` | `transcribe` | ou `translate` (para inglês, limite do Whisper) |
| `device` | `cpu` | `cpu`/`cuda`/`auto` |
| `backend` | `auto` | forçar `openai-whisper`/`faster-whisper`/`whisper.cpp` |
| `max_line_width` | 42 | caracteres por linha |
| `max_line_count` | 2 | linhas por legenda (texto nunca é truncado; o segmento divide) |
| `min_duration` | 0.8 s | duração mínima de cada legenda |
| `max_duration` | 7.0 s | acima disso o segmento é dividido |
| `offset` | 0 | deslocamento de todos os timestamps (s) |
| `word_timestamps` | off | divisão precisa por palavra em vez de proporcional |
| `initial_prompt` | — | nomes próprios/jargão para guiar o Whisper |
| `allow_empty_srt` | off | sem backend, criar SRT vazio marcado no plano |
| `dry_run` / `check` | off | validar/reportar sem transcrever |

## Como os segmentos são tratados

- texto vazio é descartado; segmentos fora de ordem são ordenados;
- sobreposição encurta o segmento anterior (sem apagar texto);
- segmento longo demais (caracteres ou duração) é dividido — por
  timestamps de palavra quando disponíveis (`split_method:
  "word-timestamps"` no plano), senão proporcionalmente aos caracteres
  (`"proportional"`, aproximação declarada, não escondida);
- cada legenda respeita `min_duration` e a quebra `max_line_width ×
  max_line_count`.

## Plano JSON (`plan_version: 1`)

```json
{
  "plan_version": 1,
  "script": "auto-captions",
  "status": "ok",
  "backend": "openai-whisper",
  "model": "base",
  "language_detected": "pt",
  "segment_count": 2,
  "segments": [
    {"index": 1, "start": 0.0, "end": 2.4,
     "text": "Olá, mundo.", "lines": ["Olá, mundo."]}
  ],
  "warnings": []
}
```

`status` ∈ `ok | blocked | dry_run | error`. Em `blocked`/`error` o
campo `reason` explica e `backends_checked` lista o que foi procurado.

## Códigos de saída

`0` ok · `2` uso inválido/entrada ausente · `3` sem backend ·
`4` backend falhou.

## Testes

```bash
python3 -m unittest test_auto_captions -v
```

Os testes usam só a biblioteca padrão e um módulo `whisper` falso
injetado — provam SRT+plano e o fallback sem baixar modelo nenhum.
