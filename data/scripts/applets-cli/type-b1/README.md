# Applets tipo B1 — Fase 23 (projeto .kdenlive)

Tipo B = o applet **cria um arquivo `.kdenlive` novo e editável** (não mexe
num projeto aberto). Um comando só, sem interativo, `--json` em tudo:
pensado para agente fraco copiar, colar e ler o JSON de saída.

## Comandos (copiar e colar)

```bash
# 1. O que esta máquina tem de transcrição?
python3 type_b1.py check --json

# 2a. Legenda a partir de um .srt que você já tem (não precisa de backend)
python3 type_b1.py legenda --input video.mp4 --srt video.srt --output projeto.kdenlive --json

# 2b. Legenda automática (só funciona se houver backend instalado — ver check)
python3 type_b1.py legenda --input video.mp4 --output projeto.kdenlive --language pt --json

# 3a. Cortes por cena automáticos (ffmpeg)
python3 type_b1.py cortes --input video.mp4 --output projeto.kdenlive --threshold 0.4 --json

# 3b. Cortes manuais em segundos
python3 type_b1.py cortes --input video.mp4 --output projeto.kdenlive --cuts 2.5,5.0 --json

# 4. Validar um projeto gerado
python3 type_b1.py validar --project projeto.kdenlive --json

python3 type_b1.py --help        # ajuda completa com exemplos
python3 type_b1.py legenda --help
```

## O que sai

- **`legenda`** → `projeto.kdenlive` + `projeto.kdenlive.ass` +
  `projeto.srt`. A legenda é a **faixa de legenda nativa** do Kdenlive:
  abra o projeto e edite na GUI (texto/tempo/estilo); ao salvar, o
  Kdenlive regrava o `.kdenlive.ass`. O `.srt` ao lado é cópia de revisão
  (editar ele **não** muda o projeto). Mantenha `.kdenlive` e
  `.kdenlive.ass` juntos, na mesma pasta.
- **`cortes`** → `projeto.kdenlive` com um clipe por cena já cortado em
  V1+A1, em sequência, com guias ("Cena 2", "Cena 3"...) nos cortes.
  Arraste/apague/reordene na GUI como qualquer clipe.
- Toda geração **valida o próprio XML** antes de responder; o resultado
  vai em `validation` no JSON. `validar` faz a mesma checagem depois.

## Códigos de saída

| código | significado |
|---|---|
| 0 | ok (projeto gerado e válido) |
| 2 | uso/entrada inválida (arquivo não existe, `--cuts` torto...) |
| 3 | **sem backend de transcrição** e sem `--srt` — nada foi inventado |
| 4 | backend/ffmpeg existe mas falhou |
| 5 | projeto gerado mas a validação falhou |

Com `--json`, **sempre** sai um único objeto JSON em stdout, inclusive nos
erros (`status`, `error`, `next_step` quando houver).

## Backends de transcrição (ordem do `--backend auto`)

1. `openai-whisper` — `pip install openai-whisper`
2. `faster-whisper` — `pip install faster-whisper`
3. `whisper.cpp` — binário `whisper-cli` no PATH + `--model-path ggml-*.bin`
4. `vosk` — `pip install vosk` + `--vosk-model <pasta do modelo>`

Sem nenhum deles, use `--srt`. O applet nunca inventa legenda.

## Ajustes úteis

- `--threshold` (cortes): 0–1, **menor = mais cortes**. Padrão 0.4.
  Cena muito parecida com a anterior pode não ser detectada; nesse caso
  baixe o threshold ou use `--cuts`.
- `--min-scene`: cenas mais curtas que isso (segundos) são fundidas na
  anterior. Padrão 0.5.
- `--model` (legenda): `tiny/base/small/medium/large`. Maior = mais
  preciso e mais lento; o backend baixa o modelo na primeira vez.
- `--name`: nome da sequência no projeto.

## Testes e exemplo

```bash
python3 -m unittest discover -s tests -v
```

`examples/` tem mídia sintética de 3 cenas (preta/branca/azul, 6s) e os
dois projetos gerados dela (`demo-legenda.kdenlive`,
`demo-cortes.kdenlive`), já validados. Só biblioteca padrão do Python;
ffmpeg/ffprobe são usados para sondar a mídia e detectar cenas.
