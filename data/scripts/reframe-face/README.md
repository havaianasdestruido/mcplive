# Reenquadrar seguindo o rosto (`reframe-face`)

Script da **Fase 18** do MCPLive (scripts Python dentro do editor). Ele detecta
o rosto num clipe e gera **keyframes do efeito Transform** (`qtblend`,
parâmetro `rect`) que reenquadram o vídeo no aspecto alvo — o caso clássico é
transformar um vídeo 16:9 em vertical 9:16 seguindo a pessoa, sem cortar a
cabeça quando ela anda pelo quadro.

O script **não edita projeto nenhum**: ele emite JSON, e quem aplica é o
runner do editor (com undo) ou o agente via MCP, usando os mesmos parâmetros.
`manifest.json` descreve parâmetros, entradas, saídas e permissões para a UI
montar o formulário e para o MCP expor a mesma coisa.

## Uso rápido

```bash
# 16:9 -> 9:16 seguindo o maior rosto, câmera suavizada (padrões)
python3 reframe_face.py entrevista.mp4 -o keyframes.json

# Quadrado, mais fechado no rosto, pan mais lento e teto de velocidade
python3 reframe_face.py entrevista.mp4 --aspect 1:1 --zoom 1.3 \
    --smoothing 0.92 --max-pan-speed 240 -o keyframes.json

# Melhor detecção: YuNet (modelo ONNX do OpenCV Zoo) via OpenCV
python3 reframe_face.py entrevista.mp4 --model face_detection_yunet_2023mar.onnx

# Sem OpenCV: detecções vindas de outro modelo (Fase 15, MediaPipe, ...)
python3 reframe_face.py --detections-json deteccoes.json -o keyframes.json

# Só um trecho do clipe, keyframes já no frame da timeline
python3 reframe_face.py entrevista.mp4 --in-point 12.5 --duration 30 \
    --start-frame 375
```

## Saída

JSON `mcplive.reframe-face/v1`:

```json
{
  "status": "ok",
  "target": {"aspect": 0.5625, "width": 1080, "height": 1920},
  "coverage": {"sampled": 150, "detected": 142, "held": 6, "fallback": 2, "ratio": 0.9467},
  "warnings": [],
  "keyframes": [
    {"frame": 0, "time": 0.0,
     "rect": "-812.44 -0.00 3413.33 1920.00 1",
     "rect_xywh": [-812.44, 0.0, 3413.33, 1920.0],
     "crop_rect": [457.0, 0.0, 607.5, 1080.0],
     "face": [700.0, 210.0, 220.0, 280.0], "confidence": 0.93,
     "source": "face"}
  ]
}
```

- **`rect`** é a string pronta para o parâmetro `rect` do Transform: o frame
  inteiro da fonte é escalado para o crop preencher o projeto, então `x`/`y`
  negativos são esperados (a parte fora do crop cai fora do quadro).
- **`crop_rect`** é a mesma janela em pixels da fonte, para quem prefere um
  efeito de crop ou `ffmpeg -vf crop=w:h:x:y`.
- **`source`** diz de onde veio cada keyframe: `face` (detectado), `held`
  (posição segurada numa falha curta) ou `fallback-center` (sem rosto, crop
  no centro). Interpolação recomendada: linear (a suavização já vem no
  caminho; keyframes redundantes são podados por `--keyframe-epsilon`).

## Parâmetros

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `--aspect` | `9:16` | Aspecto alvo (`9:16`, `1:1`, `4:5`, `16:9`...) |
| `--smoothing` | `0.85` | Suavização da câmera: `0` segue o centro cru (treme), perto de `1` quase congela |
| `--margin` | `0.08` | Margem mínima entre o rosto e as bordas laterais/topo do crop, fração do crop |
| `--zoom` | `1.0` | `1` = crop mais largo p/ o aspecto; `1.5` = 50% mais fechado |
| `--vertical-bias` | `0.42` | Altura do centro do rosto no crop (respiro acima da cabeça) |
| `--backend` | `auto` | `yunet` (OpenCV+ONNX) > `haar` (OpenCV embutido) > `detections` |
| `--model` | — | Modelo YuNet `.onnx`; habilita o backend `yunet` |
| `--sample-fps` | `5` | Detecções por segundo |
| `--min-confidence` | `0.6` | Confiança mínima da detecção |
| `--face-index` | `-1` | `-1` maior rosto; `0,1,...` n-ésimo maior |
| `--hold-seconds` | `1.0` | Segura a posição em falhas curtas de detecção |
| `--max-pan-speed` | `0` | Teto de velocidade do crop (px/s da fonte); `0` = sem teto |
| `--deadzone` | `2` | Ignora movimentos menores que isso (px), contra tremida |
| `--keyframe-epsilon` | `4` | Poda keyframe que move o centro menos que isso (px) |
| `--keyframe-max-interval` | `2` | Keyframe pelo menos a cada tantos segundos |
| `--fallback` | `center` | `center` = crop centralizado marcado; `fail` = erro, saída 3 |
| `--in-point` / `--duration` | `0` / tudo | Trecho analisado do arquivo |
| `--start-frame` | `0` | Frame do clipe na timeline, somado aos keyframes |
| `--project-width/height` | lado curto 1080 | Tamanho do frame do projeto |

## Fallback honesto

Sem OpenCV, sem modelo ou sem nenhum rosto detectado, o script **não inventa
um tracking**:

- `--fallback center` (padrão): emite um único keyframe de crop centralizado,
  `status: "fallback"`, `source: "fallback-center"`, o motivo em `warnings`
  (e no stderr). Cobertura parcial também é reportada em `coverage` e vira
  aviso quando o rosto aparece em menos da metade das amostras.
- `--fallback fail`: `status: "error"`, nenhum keyframe, código de saída 3 —
  para automação que não pode publicar reframe sem tracking.

Códigos de saída: `0` ok/fallback, `2` erro de uso/entrada, `3` fallback=fail.

## Detecções externas (`--detections-json`)

```json
{"width": 1920, "height": 1080, "fps": 30,
 "frames": [{"frame": 0, "time": 0.0,
             "faces": [{"x": 700, "y": 210, "w": 220, "h": 280, "confidence": 0.93}]}]}
```

Coordenadas em pixels da fonte (ou `"normalized": true` para 0–1); `faces`
também aceita listas `[x, y, w, h, confiança?]`. É o caminho para modelos da
Fase 15 e para testes sem OpenCV.

## Dependências e limites

- Obrigatório: Python ≥ 3.10 e `ffprobe` (sonda o vídeo).
- Opcional: `opencv-python` para detectar no próprio vídeo; YuNet precisa do
  arquivo `.onnx` (não é baixado automaticamente — download de modelo é a
  Fase 14). Haar só pega rosto frontal e sofre em perfil/pouca luz.
- Um rosto por vez (o maior, ou `--face-index`); sem re-identificação entre
  cortes — rode por clipe/trecho. Rotação não é corrigida.
- Testes: `python3 -m unittest test_reframe_face.py` (sem OpenCV).
