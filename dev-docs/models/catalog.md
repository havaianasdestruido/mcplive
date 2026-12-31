<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Catálogo: o que existe, o que é candidato

Conferido arquivo a arquivo nesta árvore em 30/12/2026. Tamanho, licença dos
pesos e hardware mínimo **não** foram levantados aqui de propósito: são dados
que precisam ser verificados na fonte de cada modelo antes de publicar, e
inventar número em catálogo é como usuário baixa 10 GB sem saber.

## Já existe nesta árvore (herdado do Kdenlive)

| Capacidade | Onde | Como o modelo chega hoje |
|---|---|---|
| Transcrição Whisper | `data/scripts/whisper/` (`whisperquery.py`, `whispertotext.py`, `whispertosrt.py`) | Dependências Python via `requirements-whisper.txt` (+ variantes `requirements-cuda*.txt` por versão de CUDA); modelo escolhido na configuração de plugins |
| Transcrição Vosk | `data/scripts/vosk/` (`speech.py`, `speechtotext.py`) | Modelos baixados manualmente pelo usuário para a pasta `speechmodels` (a UI só linka a página de modelos) |
| Tradução SeamlessM4T v2 | `data/scripts/whisper/seamlessquery.py` | `facebook/seamless-m4t-v2-large` via `from_pretrained` (cache do Hugging Face); a UI tem ação "Download (1.4Gb)" em `src/dialogs/settings/pluginssettings.cpp` |
| Máscara automática SAM 2.1 | `data/scripts/automask/` | URLs dos 4 tamanhos (tiny/small/base+/large) em `sammodelsinfo.rc`, download pela tela de plugins; SAM-2 vem como zip de commit fixo (`requirements-sam.txt`) |
| Transcrição via MCP | tool `transcribe` (`src/mcp/tools/transcribe_tools.cpp`) | Reusa Whisper/Vosk configurados, ou `whisper.cpp`/CLI do OpenAI Whisper se presentes; sem backend, erro com passos de instalação |

Problemas que a Fase 14 manda auditar e que este desenho precisa resolver:
cada fluxo baixa de um jeito, dependência Python é o ponto frágil
(principalmente no Windows), não há retomada/integridade uniformes e o MCP não lista
nem baixa modelo — só usa o que já estiver instalado.

## Candidatos da Fase 15 (avaliar, não prometer)

Do PLAN.md: legendas/tradução automática, dublagem/voice cloning, remoção de
fundo (matting), upscale/restauração, estabilização, detecção de
cena/objetos/rostos, remoção de silêncio por IA, separação de áudio
(voz/música), denoise, colorização, interpolação de frames, geração de
imagem/vídeo e busca semântica no bin.

Ordem sugerida de avaliação (critério: valor por GB baixado e resultado que
vira clip/legenda/efeito com undo, sem depender de nuvem):

1. **O que já existe, unificado** — Whisper/Vosk/Seamless/SAM no catálogo
   único primeiro; é o aceite da Fase 14 e destrava o resto.
2. **Texto e áudio leves** — tradução de legendas, denoise, separação
   voz/música, remoção de silêncio assistida.
3. **Visão sobre a timeline** — detecção de cena/rostos/objetos, matting,
   estabilização; resultado como keyframes/máscara editáveis.
4. **Pesados e gerativos por último** — upscale, interpolação, colorização,
   geração de imagem/vídeo e voice cloning: maior custo de hardware, licenças
   mais restritivas e risco de uso indevido (voz de terceiros exige
   consentimento explícito na UI, não só nos termos).

## Critérios de entrada no catálogo

Uma entrada só sai de "candidato" para "catálogo" quando tiver, verificados
na fonte: id estável, tarefa, origem oficial dos pesos, licença dos pesos
(não só do código), tamanho de download e em disco, hardware mínimo
(CPU/GPU/VRAM), dependências Python exatas por plataforma, hash SHA-256 de
cada artefato, e um vídeo-prova via MCP (aceite da Fase 15). Entrada sem
algum desses campos fica marcada como incompleta e fora da lista padrão da
GUI — ver o formato em `catalog.example.json` e as regras em
`download-contract.md`.
