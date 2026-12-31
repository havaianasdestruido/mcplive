<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Thumbnail (`org.mcplive.applet-thumbnail`)

Extrai um frame (ou vários, espaçados) como imagem de capa. Opcional: frame mais representativo da janela pelo filtro thumbnail do FFmpeg. Sem IA. Applet utilitário da Fase 22: **sem IA, sem modelo, sem rede** —
só `ffmpeg`/`ffprobe` determinísticos. Não toca o projeto nem o formato
`.kdenlive`: lê um arquivo e escreve arquivo(s) novo(s) na pasta escolhida.

## Fluxo de interação (GUI, MCP e terminal — o mesmo)

1. **Seletor nativo** de arquivo para `input_file` (kdialog/zenity no Linux,
   diálogo do sistema no Windows/macOS; a GUI do editor abre o seletor dela
   para parâmetros `file`/`directory` do manifesto). Sem seletor disponível
   (headless/MCP), o caminho vem como parâmetro dentro das raízes permitidas.
2. **Parâmetros um por vez**, na ordem do `manifest.json`, cada um com
   padrão, faixa/opções e validação imediata. No terminal: `--interactive`
   pergunta um por vez (Enter aceita o padrão; `?` abre o seletor nativo
   para caminho). No MCP, o host pergunta na mesma ordem (elicitation).
3. **Confirmação final** com resumo do plano (entrada, parâmetros, saídas,
   sobrescritas) antes de escrever qualquer arquivo. No terminal é o
   `[s/N]` final; no modo não interativo a primeira chamada devolve o plano
   em JSON com `status: "awaiting_confirmation"` (código de saída 3) e só a
   chamada repetida com `--yes` — o `confirm_token` do host, já que o
   manifesto declara `destructive: true` — executa. `--dry-run` devolve só
   o plano (saída 0).

stdout é sempre JSON (`status`, `params`, `outputs`, resumo); perguntas e
progresso vão para stderr. Códigos de saída: 0 ok/plano, 1 falha de
execução (ffmpeg), 2 uso/parâmetro inválido ou saída já existente sem
`overwrite`, 3 cancelado na confirmação ou confirmação pendente.

## Parâmetros

| Parâmetro | Tipo | Padrão | O que faz |
|---|---|---|---|
| `input_file` | file | — | Vídeo de entrada (seletor nativo no modo interativo). |
| `output_dir` | directory | . | Pasta que recebe <nome>_thumb.<formato>. |
| `time_seconds` | duration_seconds | 1.0 | Ignorado quando count > 1 (usa espaçamento). |
| `count` | integer | 1 | Mais de 1 = frames espaçados pela duração. |
| `width` | integer | 1280 | Altura proporcional, sempre par. |
| `format` | enum | jpg | jpg para capa, png sem perda, webp leve. |
| `quality` | integer | 3 | Escala -q:v do FFmpeg. |
| `representative` | boolean | False | Filtro thumbnail do FFmpeg escolhe o frame típico da janela (sem IA). |
| `window_seconds` | duration_seconds | 5.0 | Só usado com representative ligado. |
| `overwrite` | boolean | False | Sem isto, o applet recusa se alguma saída já existir. |

## Exemplos

```sh
# interativo: seletor nativo + um por vez + confirmação final
python3 applet_thumbnail.py --interactive

# plano sem escrever nada
python3 applet_thumbnail.py --input-file video.mp4 --output-dir saida --dry-run

# executando (confirmação final já dada pelo usuário/host)
python3 applet_thumbnail.py --input-file video.mp4 --output-dir saida --yes
```

## Integração

Registrar em `data/scripts/CMakeLists.txt`:
`add_subdirectory(applet-thumbnail)`. Entrada correspondente em `additions.md`
(texto no `REPORT.md` da Fase 22, fatia c-utils1). Testes sintéticos:
`test_applet_thumbnail.py` nesta pasta (mídia gerada com lavfi, sem fixture binária).
