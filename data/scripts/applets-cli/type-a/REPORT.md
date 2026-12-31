# REPORT — Fase 23, frente applets tipo A (MP4 direto, sem IA)

Data: 30/12/2026. Local: `~/workspace/mcplive-phase23/type-a/`.
Sem push (nada commitado; pasta nova fora de repo).

## Entregue

8 applets CLI Python (só stdlib + ffmpeg/ffprobe), executáveis, com
`_common.py` compartilhado, `README.md` e `tests/run_tests.py`:

| Applet | Implementação |
|---|---|
| `cortar-silencio.py` | `silencedetect` (limiar dB, tolerância = duração mínima do silêncio), inverte intervalos, respiro ms em volta da fala, funde trechos encostados, remonta trim+concat. Vídeo ou só áudio. |
| `chroma-key.py` | `chromakey` (cor/similaridade/suavidade) → WebM VP9 alfa (`yuva420p`, opus) e/ou MOV ProRes 4444 (`yuva444p12le`, PCM). |
| `normalizar-loudness.py` | `loudnorm` 2 passes (mede e aplica com `measured_*` + `linear=true`); presets youtube/spotify/tiktok/instagram −14, podcast −16, broadcast −23 LUFS; vídeo copiado sem re-encode. |
| `extrair-audio.py` | wav/flac/mp3/m4a/opus/ogg, bitrate/sample-rate/canais, corte `--inicio/--fim`, `--copiar` sem re-encode quando o codec bate. |
| `thumbnail.py` | `--tempo`, `--porcentagem` ou `--melhor` (filtro `thumbnail` no miolo 10–90%); jpg/png/webp, `--largura`. |
| `velocidade.py` | `setpts` + `atempo` em cadeia (fatores ≤2 por elo), tom preservado; `--tom-junto` via asetrate; 0.1–8x. |
| `fade-lote.py` | `fade`+`afade` em lista de arquivos e/ou `--pasta [--recursivo]`; falha de um arquivo não derruba o lote (relatório por arquivo, exit 1 se algo falhou). |
| `redimensionar.py` | presets (4k…360p, vertical, quadrado), `--largura/--altura/--tamanho`, modos manter/preencher (crop)/barras (pad)/esticar. |

Convenções em todos: `--help` com exemplos, `--json` (resultado +
comando ffmpeg; erro também em JSON com exit 1), `-y/--overwrite`
(sem ele não sobrescreve), `--dry-run`, saída padrão com sufixo ao
lado da entrada, erros amigáveis em pt-BR, MP4 = H.264 CRF18 +
AAC 192k + faststart.

## Testes — 29/29 PASS

`python3 tests/run_tests.py` (ffmpeg 9.1, Python 3.12): gera mídia
sintética (testsrc2, tons, silêncios cronometrados, fundo verde com
caixa vermelha, tom a −55 LUFS) e valida por ffprobe/medição, não só
exit code. Destaques:

- Silêncio: 5.50s → 2.99s, 3 trechos mantidos exatamente nos
  intervalos esperados com respiro de 120ms.
- Chroma: WebM com tag `alpha_mode=1`; MOV `yuva444p12le`; alfa do
  canto (fundo) medido = 0 nos dois formatos (transparente de verdade).
- Loudness: −55.05 LUFS → alvo −14; saída remedida em −14.05 LUFS.
- Extrair: mp3 128k e m4a por cópia direta (sem re-encode).
- Thumbnail: 3 modos, 640×360 conferido no arquivo.
- Velocidade: 2x (4s→2.07s) e 0.5x só-áudio (4s→7.98s).
- Fade lote: 3 ok + 1 arquivo curto demais = falha parcial reportada,
  exit 1, demais saídas geradas.
- Redimensionar: 640×360 por largura, 720×1280 vertical preencher,
  720×720 barras — dimensões finais lidas do arquivo gerado.
- `--help` dos 8, erro em JSON, `--dry-run` sem criar arquivo.

Saídas de teste (15 MB) foram removidas após a rodada; o script as
regenera em `tests/output/`.

## Pegadinhas encontradas (e tratadas)

1. **VP9 alfa some em silêncio**: sem `format=yuva420p` depois do
   `chromakey`, o grafo negocia `yuv420p` e descarta o alfa. E mesmo
   correto, o ffprobe com decoder nativo reporta `yuv420p` — o alfa
   está na tag `alpha_mode=1` e só aparece decodificando com
   `-c:v libvpx-vp9`. Documentado no código e no teste.
2. **`%` em texto de `--help`** quebra o argparse (`%%` necessário).
3. **signalstats em ProRes 12-bit** lê alfa em escala maior; o teste
   força `format=gray` antes de medir.

## Limites / não feito

- Cortar-silencio re-encoda sempre (trim+concat); sem modo stream-copy
  (cortes fora de keyframe exigiriam isso de qualquer forma).
- Chroma é o `chromakey` clássico (cor sólida); sem despill.
- Loudness em arquivo muito curto/silencioso pode cair no modo
  dinâmico do loudnorm (o próprio filtro decide; `linear=true` é pedido).
- Nenhuma integração com a GUI/MCP do mcplive nesta frente — são CLIs
  standalone prontos para serem chamados (JSON pensado para isso).
