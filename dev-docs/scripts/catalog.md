<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Catálogo de scripts

## Presentes em `data/scripts/` (herdados do Kdenlive)

Chamados pelo editor como processos externos; dependências Python são
instaladas à parte (o editor confere via `checkpackages.py`).

| Script | O que faz | Dependências |
|---|---|---|
| `checkpackages.py` | Confere/instala pacotes Python que os outros scripts precisam (`[mode] [packages]`) | stdlib |
| `checkgpu.py` | Lista GPUs CUDA disponíveis (`cuda:N#nome`) e sempre `cpu` | torch |
| `otiointerface.py` | Sufixos de import/export dos adapters OpenTimelineIO (`--export-suffixes`, `--import-suffixes`) | opentimelineio |
| `generate_transition_previews.py` | Gera GIFs de preview das transições MLT entre dois clipes coloridos | MLT (via subprocesso) |
| `whisper/whispertotext.py` | Transcreve áudio/vídeo com Whisper (arquivo, modelo `tiny`…`large`, device `cpu`/`cuda`) | torch, openai-whisper |
| `whisper/whispertosrt.py` | Idem, gerando `.srt` (opções `device`, `task` transcribe/translate, `language`) | idem |
| `whisper/whisperquery.py` | Consulta/download de modelos Whisper (`task`, `model`, `url`, `download_root`) | requests, whisper |
| `whisper/seamlessquery.py` | Download do modelo SeamlessM4T v2 (`facebook/seamless-m4t-v2-large`) p/ tradução | transformers |
| `vosk/speechtotext.py`, `vosk/speech.py` | Transcrição offline com Vosk (`-S/--src` arquivo de áudio) | vosk, srt |
| `automask/sam-objectmask.py` | Máscara de objeto com SAM2 (pontos/caixa → máscara por frame); modelos em `sammodelsinfo.rc`, build em `kdenlive_build_sam.py` | torch, numpy, Pillow; `requirements-*.txt` por versão de CUDA |

Requisitos versionados ficam ao lado de cada script
(`whisper/requirements-*.txt`, `automask/requirements-*.txt`, variantes por
CUDA) — instalar a variante errada é a causa nº 1 de "script não roda".

## Registrados para a 2.0 (Fase 18) — ainda não nesta árvore

Fonte: [`additions.md`](../../additions.md). Não documentar como disponível
até o diretório existir e o aceite passar.

| Script | O que fará | Contrato já definido |
|---|---|---|
| `auto-captions/` | Legenda automática Whisper sem sair do editor/MCP | Produz `.srt` + plano JSON; sem backend, plano `blocked` e saída 3 |
| `split-scenes/` | Divide vídeo em um arquivo por cena (score `scene` do FFmpeg) | Stdlib + `ffmpeg`/`ffprobe`; lista de cenas em JSON no stdout |
| `track-object/` | Segue mão/objeto p/ reframe/overlay | Saída JSON `mcplive.track-object/1` (keyframes normalizados/pixel, visibilidade, animated rect MLT); backends MediaPipe/OpenCV opcionais, template NCC embutido |
| `userscripts/` | Infra de scripts do usuário: descoberta, manifest, permissões | Módulo `mcplive_userscripts.py`, exemplo `hello-mcplive`; doc prevista em `dev-docs/userscripts.md` |

Nenhum deles está exposto como tool MCP ainda; o `manifest.json` de cada um
declara os parâmetros para a exposição futura usar os mesmos nomes/padrões.
