<!-- SPDX-FileCopyrightText: 2026 mcplive contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->

# Chroma Key — applet sem IA (Fase 22)

Remove o fundo de cor sólida (tela verde/azul) e exporta com **transparência
de verdade**, ou emite um **plano MCP** para aplicar os efeitos nativos no
clip da timeline. Nada de modelo de IA: é matemática de cor
(`chromakey` + `despill` do ffmpeg; `frei0r.select0r` +
`frei0r.keyspillm0pup` no editor).

## Applet (GUI)

```bash
python3 script.py --gui
```

- **Seletor nativo** de arquivo (diálogo do sistema via tkinter) e de
  destino na exportação.
- **Cor do fundo** de três jeitos: **picker** nativo de cor, **hex**
  (`00B140` / `#00B140`) ou **sample** — clique no frame exibido, ou botão
  "Sample nos cantos" (mediana dos 4 cantos, onde o fundo costuma estar).
- Sliders: **tolerância** (similarity), **suavidade da borda** (blend) e
  **spill** (despill).
- Botões: exportar WebM, exportar MOV, salvar plano MCP (JSON).

## CLI

```bash
# sample automático nos cantos, exporta os dois formatos
python3 script.py --input verde.mp4 --sample-corner --format both --out-dir out/

# cor fixa + ajuste fino
python3 script.py --input clip.mp4 --color 00B140 --tolerance 0.18 \
    --smoothness 0.08 --spill 0.6 --format webm

# sample num ponto (x,y do frame) e plano MCP em vez de exportar
python3 script.py --input clip.mp4 --sample 12,12 --mcp-plan clip:<uuid>

# verificar alpha de um arquivo já exportado
python3 script.py --verify clip-alpha.webm

python3 script.py --self-test
```

Sem `--color`/`--sample`, o padrão é sample nos cantos. Erros saem em JSON
no stderr: exit 2 parâmetro inválido, 3 ffmpeg/ffprobe, 4 mídia ilegível.

## Parâmetros

| Parâmetro | Padrão | O quê |
|---|---|---|
| `color` | sample cantos | Cor do fundo, hex RRGGBB |
| `tolerance` | 0.15 | Similarity: distância da cor que ainda vira transparente (0.01–1; 0.10–0.25 típico; alto demais come roupa/cabelo da cor da tela) |
| `smoothness` | 0.05 | Blend/Slope: largura da transição do alpha na borda (0 = corte duro, serrilhado) |
| `spill` | 0.5 | Despill: remove o reflexo verde/azul no sujeito (0 desliga; só tela verde/azul) |
| `crf` | 28 | Qualidade do VP9 (só WebM) |

Cadeia direta: `chromakey=color=0xRRGGBB:similarity=T:blend=S` +
`despill=type=green|blue:mix=spill` (quando aplicável).

## Formatos de exportação com alpha

| | WebM VP9 alpha | MOV ProRes 4444 alpha |
|---|---|---|
| Encoder | `libvpx-vp9`, `yuva420p`, `auto-alt-ref=0`, CRF | `prores_ks` profile 4, `yuva444p10le` (ffprobe mostra `yuva444p12le`), vendor `apl0` |
| Alpha | Side data do WebM (`alpha_mode=1`); ffprobe mostra `pix_fmt=yuv420p` | No próprio stream (`yuva444p12le`) |
| Tamanho | Pequeno (perda, 4:2:0 — borda do alpha subamostrada) | Grande (quase sem perda, 4:4:4:4, 10/12-bit) |
| Áudio | Opus 128k | PCM s16le |
| Onde usar | Navegador, OBS, overlay web, Discord/Telegram | Edição (Kdenlive/Premiere/Resolve), arquivo intermediário, reimportar na timeline |
| Pegadinhas | Player/decoder sem suporte ao alpha mostra fundo preto; o decoder nativo `vp9` do ffmpeg **ignora** o alpha — para decodificar com alpha use `-c:v libvpx-vp9` na entrada. `auto-alt-ref` ligado também quebra o alpha em players | Arquivo enorme; alguns players simples não tocam ProRes |

**MP4/H.264 não guarda alpha** — exportar chroma para MP4 achata a
transparência em preto. Para sequência de imagens, PNG/TIFF com alpha é a
alternativa clássica (fora do escopo deste applet).

## Via MCP (timeline)

`--mcp-plan clip:<uuid>` emite JSON dry-run (`applied: false`) com, em
ordem:

1. `effect_edit add` `frei0r.select0r` (Chroma Key: Advanced) —
   `Color to select=0xrrggbbff`, deltas ≈ tolerância×1.4, `Slope` =
   suavidade, `Invert selection=1`.
2. `effect_edit add` `frei0r.keyspillm0pup` (Key Spill Mop Up), se
   `spill > 0` — `Key color`, `Tolerance` ≈ tolerância×1.6,
   `Operation 1=1` (De-Key), `Amount 1` = spill.

Inclui ainda a alternativa básica (`chroma`, MLT: `key` + `variance`, sem
despill) e a nota de render com alpha. Aplicar é do runner/agente: um undo
nomeado, conferir com `preview_frame`, `clip_id` vindo de `timeline_get`.

## Verificação de alpha

`--verify` (e toda exportação) roda ffprobe + mede o alpha de um frame
(`alphaextract` + `signalstats`): `has_alpha`, `alpha_corner_mean`
(fundo ≈ 0) e `alpha_frame_mean`. No WebM a medição decodifica com
`libvpx-vp9`, senão o alpha some da leitura mesmo estando no arquivo.

## Teste

`--self-test` gera vídeo verde sintético (fundo `00B140`, caixa vermelha
andando, tom senoidal), amostra a cor nos cantos, exporta os dois formatos
e exige: alpha presente, canto ≈ 0 (fundo transparente) e centro da caixa
> 200 (sujeito opaco).

## Limites honestos

- Fundo precisa ser cor razoavelmente uniforme e iluminada; sombra/vinheta
  forte pede tolerância maior e come borda do sujeito. Sem IA, sem
  segmentação: roupa da cor da tela vira buraco.
- Despill só para tela verde/azul (limite do filtro do ffmpeg); outra cor
  de fundo exporta sem despill (a cadeia no JSON de saída mostra isso).
- GUI exige tkinter + display; CLI é stdlib + ffmpeg/ffprobe apenas.
- Instalação no editor (CMake `data/scripts/`, registro no runner) fica
  para a integração, padrão dos outros scripts da Fase 18.
