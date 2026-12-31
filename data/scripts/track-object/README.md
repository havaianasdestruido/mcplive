<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# track-object — seguir mão / objeto (Fase 18)

Segue uma **mão** ou um **objeto** ao longo de um clipe e produz
**keyframes de posição/tamanho** em JSON, prontos para dirigir um efeito
Transform, um título/overlay que acompanha o alvo, uma máscara ou um
reenquadramento. Também emite a string de *animated rect* do
Kdenlive/MLT (`frame=x y w h opacity;...`) para colar direto num
parâmetro `rect`.

É um script da biblioteca Python da Fase 18 do mcplive: os parâmetros
ficam declarados em [`manifest.json`](manifest.json) (mesmos nomes na UI
do editor e via MCP) e a implementação é um CLI Python sem dependência
do editor: [`track_object.py`](track_object.py).

## Backends

| Backend | Precisa de | Seed (`--bbox`) | Observações |
|---|---|---|---|
| `mediapipe` | `mediapipe` + `numpy` | não (só mão) | Landmarks da mão; caixa centrada no ponto escolhido (`--hand-landmark palm\|wrist\|index_tip\|thumb_tip`), tamanho acompanha a mão. |
| `opencv` | `opencv-python` | sim | CSRT (preciso, acompanha escala), KCF ou MOSSE (rápidos). Serve para objeto e para mão tratada como objeto. |
| `template` | `numpy` + `ffmpeg`/`ffprobe` | sim | Template matching por correlação normalizada (NCC), embutido. Caixa de tamanho fixo; melhor em alvo rígido, com textura, sem rotação/escala forte. |

`--backend auto` (padrão): mão sem seed → `mediapipe`; senão `opencv`
se estiver instalado; senão `template`. Fixe o backend para resultados
reprodutíveis entre máquinas.

## Uso

```sh
# Mão, sem seed (MediaPipe), seguindo a ponta do indicador
./track_object.py clipe.mp4 --mode hand --hand-landmark index_tip -o mao.json

# Objeto semeado aos 2,5 s com caixa normalizada (0..1)
./track_object.py clipe.mp4 --start 2.5 --bbox 0.40,0.30,0.18,0.25 -o objeto.json

# Mão sem MediaPipe: semeie uma caixa em volta dela (pixels)
./track_object.py clipe.mp4 --mode hand --bbox 320,180,120,90 --backend template

# Passada rápida de prévia
./track_object.py clipe.mp4 --bbox 320,180,120,90 --step 3 \
    --analysis-width 480 --epsilon 6 --max-keyframe-interval 15

# Validar entrada/parâmetros sem rastrear (imprime o plano em JSON)
./track_object.py clipe.mp4 --bbox 320,180,120,90 --dry-run
```

Sem `-o`, escreve `<entrada>.track.json`; `-o -` imprime no stdout.
Erros de uso/dependência saem com código 1 e mensagem no stderr (nada de
traceback para erro esperado).

## Parâmetros

Todos estão em `manifest.json` com tipo, padrão, faixa e descrição —
essa é a fonte da verdade para UI/MCP. Resumo dos que mais importam:

- `--mode object|hand`, `--backend auto|mediapipe|opencv|template`
- `--bbox x,y,w,h` — caixa no frame de `--start`; pixels, ou frações
  0..1 (detectado automaticamente; `--bbox-normalized` força).
- `--start/--end` (s), `--step N` (analisa 1 a cada N frames).
- `--analysis-width` (padrão 640, 0 = nativo) — velocidade × alvo pequeno.
- `--search-radius` (template) — precisa cobrir o deslocamento do alvo
  entre amostras; aumente para alvo rápido ou `--step` alto.
- `--min-confidence` (padrão 0,45) — abaixo disso o alvo conta como perdido.
- `--max-gap` (padrão 12 frames) — perdas até esse tamanho são
  interpoladas (`interpolated: true`); perdas maiores viram segmento
  invisível (opacidade 0 na string MLT).
- `--smoothing` (padrão 5 amostras) — média móvel; 1 desliga.
- `--epsilon` (padrão 2 px) — redução de keyframes: só vira keyframe
  quem moveu/redimensionou mais que isso desde o último (mudança de
  visibilidade e bordas de segmento sempre viram). 0 mantém tudo.
- `--max-keyframe-interval` — força keyframe a cada N frames (0 = off).
- `--anchor` — ponto da caixa reportado como `anchor_x/anchor_y`
  (`center`, `bottom`, `top-left`, ...), ex.: `bottom` para pendurar um
  rótulo embaixo da mão.
- Mão/MediaPipe: `--hand-landmark`, `--hand-index`, `--bbox-padding`.
- OpenCV: `--tracker csrt|kcf|mosse`. Template: `--template-update`
  (0..0,5; adapta o template à aparência, cuidado com deriva).

## Saída (`mcplive.track-object/1`)

```jsonc
{
  "schema": "mcplive.track-object/1",
  "script": {"id": "track-object", "version": "1.0.0"},
  "source": {"path": "...", "width": 1920, "height": 1080,
             "fps": 30.0, "duration": 12.5, "frame_count": 375},
  "mode": "hand", "backend": "mediapipe", "anchor": "center",
  "params": { /* eco de todos os parâmetros usados */ },
  "stats": {"samples": 375, "visible_samples": 360,
            "interpolated_samples": 4, "keyframes": 87,
            "mean_confidence": 0.93},
  "segments": [{"visible": true, "start_frame": 0, "end_frame": 300,
                "start_time": 0.0, "end_time": 10.0}, /* ... */],
  "keyframes": [
    {"frame": 0, "time": 0.0, "visible": true, "confidence": 0.98,
     "interpolated": false,
     "x": 0.40, "y": 0.30, "w": 0.18, "h": 0.25,   // normalizado 0..1
     "cx": 0.49, "cy": 0.425,                        // centro normalizado
     "anchor_x": 0.49, "anchor_y": 0.425,            // ponto do --anchor
     "bbox_px": [768.0, 324.0, 345.6, 270.0]},       // pixels da fonte
    {"frame": 301, "time": 10.03, "visible": false,
     "confidence": 0.0, "interpolated": false}       // sem caixa = perdido
  ],
  "mlt_rect_keyframes": "0=768 324 346 270 1;301=768 324 346 270 0;..."
}
```

Frames são índices absolutos no arquivo fonte (respeitando `--start`),
para o consumidor somar o offset do clipe na timeline. Keyframes
invisíveis repetem o último rect conhecido com opacidade 0 na string
MLT, para a interpolação não voar para a origem.

## Limitações conhecidas

- `template`: tamanho fixo, sem rotação; alvo que muda de escala pede
  `opencv` (CSRT) ou re-seed por trecho. Caixa sem textura (cor chapada)
  é recusada com erro claro.
- Nenhum backend re-detecta o alvo depois de uma perda longa: a busca
  continua em volta da última posição (`template`) / o tracker segue
  perdido (`opencv`). Para reaquisição, rode por trechos com novo seed.
- `mediapipe` segue uma mão por vez (`--hand-index`); troca de identidade
  entre duas mãos cruzando não é tratada.

## Testes

```sh
python3 -m pytest test_track_object.py   # ou: python3 test_track_object.py
```

Cobrem NCC em imagem sintética, preenchimento de gaps, suavização,
redução de keyframes, string MLT e um rastreio de ponta a ponta com o
backend `template` num vídeo sintético gerado com ffmpeg (pulado se
ffmpeg/numpy não existirem).
