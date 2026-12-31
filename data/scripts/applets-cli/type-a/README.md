# Applets tipo A — MP4 direto, sem IA (Fase 23 mcplive)

CLIs Python simples (só biblioteca padrão + ffmpeg/ffprobe no PATH).
Cada applet é um arquivo executável independente; `_common.py` guarda
o compartilhado (probe, erros amigáveis, JSON, dry-run).

## Convenções (todos os applets)

- `--help` com descrição, parâmetros e exemplos.
- `--json`: resultado como JSON em stdout (inclui o comando ffmpeg
  executado); erro também vira `{"ok": false, "error": "..."}` com exit 1.
- `-y/--overwrite`: sem ele, saída existente é erro (nada é apagado à toa).
- `--dry-run`: mostra/monta o comando sem executar nem criar arquivo.
- Saída padrão ao lado da entrada com sufixo descritivo; `-o` muda.
- Vídeo MP4 sai H.264 (CRF 18, yuv420p, faststart) + AAC 192k.

## Applets

| Applet | O que faz | Parâmetros principais |
|---|---|---|
| `cortar-silencio.py` | Remove silêncios (silencedetect + trim/concat) | `--limiar-db -40`, `--tolerancia 0.5` (s mínimos p/ cortar), `--respiro-ms 120` |
| `chroma-key.py` | Fundo colorido → transparente | `--formato webm\|mov\|ambos` (VP9 alfa / ProRes 4444), `--cor 0x00FF00`, `--similaridade`, `--suavidade` |
| `normalizar-loudness.py` | Loudness EBU R128 em 2 passes | `--preset youtube\|podcast\|broadcast...`, `--alvo -14`, `--true-peak -1.5`, `--lra 11` |
| `extrair-audio.py` | Extrai trilha de áudio | `--formato wav\|flac\|mp3\|m4a\|opus\|ogg`, `--bitrate`, `--sample-rate`, `--canais`, `--inicio/--fim`, `--copiar` |
| `thumbnail.py` | Frame como capa | `--tempo`, `--porcentagem`, `--melhor` (filtro thumbnail), `--formato jpg\|png\|webp`, `--largura` |
| `velocidade.py` | Acelera/desacelera mantendo o tom | `--fator 0.1..8`, `--tom-junto`, `--fps` |
| `fade-lote.py` | Fade in/out em vários arquivos | arquivos e/ou `--pasta [--recursivo]`, `--saida-dir`, `--fade-in/--fade-out`, `--so-video/--so-audio` |
| `redimensionar.py` | Redimensiona vídeo | `--preset 720p\|vertical-1080x1920...`, `--largura`, `--altura`, `--tamanho LxA`, `--modo manter\|preencher\|barras\|esticar` |

## Exemplos

```bash
./cortar-silencio.py entrevista.mp4 --limiar-db -35 --respiro-ms 150
./chroma-key.py apresentador.mp4 --formato ambos
./normalizar-loudness.py podcast.mp3 --preset podcast --json
./extrair-audio.py show.mkv --formato m4a --copiar
./thumbnail.py video.mp4 --melhor --largura 1280
./velocidade.py aula.mp4 --fator 1.5
./fade-lote.py --pasta ./clipes --saida-dir ./prontos --fade-out 1
./redimensionar.py video.mp4 --preset vertical-1080x1920 --modo preencher
```

## Testes

```bash
python3 tests/run_tests.py   # gera mídia sintética e valida cada applet
```

Detalhes e resultados em `REPORT.md`.
