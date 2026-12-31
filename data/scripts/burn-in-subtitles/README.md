<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Legenda burn-in (`burn-in-subtitles`)

Queima um arquivo de legenda (.srt/.ass/.vtt) nos pixels do vídeo com o filtro subtitles do ffmpeg/libass — sem IA, a legenda já existe. Seletor nativo escolhe vídeo+legenda, parâmetros um por vez, confirmação final com token do plano; o original nunca é sobrescrito.

Applet utilitário da **Fase 22** (sem IA): matemática/ffmpeg puro, no
mesmo contrato dos scripts da Fase 18 — plano JSON em dry-run, quem
aplica é o runner do editor ou o MCP, num passo de undo nomeado.

## Fluxo

1. **Seletor nativo** — o host entrega vídeo + arquivo de legenda escolhidos (clip do bin/selecionado + faixa exportada como .srt); na CLI, `--input` posicional + `--subtitles`.
2. **Parâmetros um por vez** — o wizard pergunta um parâmetro por tela,
   na ordem do `manifest.json` (`python3 script.py --wizard` lista os
   passos; a GUI/MCP usam a mesma ordem e os mesmos nomes).
3. **Confirmação final** — a última tela mostra resumo, avisos e o que
   será aplicado. O plano traz um `confirm_token` (hash do plano):
   aplicar exige esse token, então confirmar um plano e executar outro
   (parâmetro mudado no meio) é recusado.

## Uso pela CLI

```bash
python3 script.py video.mp4 --subtitles legenda.srt
python3 script.py video.mp4 --subtitles legenda.srt --font-size 32 --box --apply --confirm <token>
python3 script.py --wizard
python3 script.py --wizard      # passos do wizard
python3 script.py --self-test   # teste sintético
python3 -m unittest test_burn_in_subtitles -v
```

## Parâmetros

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `font_name` | `DejaVu Sans` | Fonte da legenda queimada, pelo nome que o sistema conhece (fontconfig). Fonte ausente cai para uma substituta do libass — confira no plano/preview. |
| `font_size` | `24.0` | Tamanho em pontos na resolução do vídeo. 24 serve para 1080p; para vertical 1080x1920 costuma pedir 28-36. Maior = mais legível no celular, mais chance de quebrar linha. |
| `primary_color` | `#FFFFFF` | Cor do texto em #RRGGBB. Branco (#FFFFFF) ou amarelo (#FFFF00) são os clássicos de legenda queimada. |
| `outline_color` | `#000000` | Cor do contorno (e da caixa, se ligada) em #RRGGBB. Preto contrasta com qualquer fundo. |
| `outline_width` | `2.0` | Espessura do contorno em volta das letras. 0 = sem contorno (só com caixa); 2 é o padrão legível; acima de 4 vira letra de meme. |
| `bold` | `False` | Texto em negrito. Ajuda em fonte fina e em vídeo vertical visto no celular. |
| `box` | `False` | Caixa opaca atrás da legenda (BorderStyle 3 do ASS) em vez de só contorno. Máxima legibilidade, visual mais pesado. |
| `position` | `bottom` | Onde a legenda fica: embaixo (padrão), em cima (quando a interface da plataforma cobre a parte de baixo) ou no centro. |
| `margin_v` | `24` | Distância da borda (embaixo ou em cima) em pixels. Aumente para fugir da interface do Reels/TikTok (título, botões). |
| `output_suffix` | `-legendado` | Sufixo do arquivo gerado ao lado do original (o original nunca é sobrescrito). Ex.: video.mp4 vira video-legendado.mp4. |

## Saída

Plano JSON (`applied: false` no dry-run) com `summary`, `warnings`,
`confirm_token`, `wizard` e `mcp_equivalent` — o comando ffmpeg pronto para queimar e o `bin_import` posterior. Aplicar de verdade é `--apply --confirm <token>`; o original nunca é sobrescrito.
