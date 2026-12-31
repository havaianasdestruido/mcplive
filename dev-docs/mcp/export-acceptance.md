# Exportação MCP — aceite (Fase 13, a16)

`tests/mcp/acceptance_export.py` substitui o esqueleto da a01.
Aceite do PLAN: exportar o mesmo projeto pela GUI e pelo MCP com as
mesmas opções e conferir ffprobe idêntico nos parâmetros.

## Rodar (binário real)

```sh
python3 tests/mcp/acceptance_export.py --server "./build/bin/kdenlive --mcp"
# com comparação GUI (exportar manualmente na GUI com as opções do
# primeiro caso, reels 1080x1920, e passar o arquivo):
python3 tests/mcp/acceptance_export.py --server "./build/bin/kdenlive --mcp" \
    --gui-reference /tmp/gui-reels.mp4
```

O script: projeto novo, importa `tests/dataset/red.mp4` (5 frames,
25 fps, sem áudio), insere em track:3 e roda os casos `reels`,
`youtube`, `custom` (640x360/25fps/crf20/aac 48kHz/2ch/pix_fmt),
`trecho` (frames 0–2, duração ≤0,2s) e `mp3`. Cada caso: `dry_run`
conferindo params, `start`, poll de `status` até estado terminal
(timeout `--timeout`, padrão 300s), `validation.ok` do servidor e
ffprobe independente (dimensão, codec, fps, pix_fmt, áudio).
`--gui-reference` compara codec/dimensão/pix_fmt/fps/áudio GUI×MCP.
Define `MCPLIVE_MCP_ROOTS` (out-dir+repo+mídia) se não estiver no
ambiente (`--no-set-roots` desliga) e `QT_QPA_PLATFORM=offscreen`.

Áudio: fonte do dataset é muda, então stream de áudio ausente é WARN;
`--require-audio` (com mídia com áudio via `--media`) torna erro.

## Sem binário

- `--probe-only tests/dataset/red.mp4`: exercita a lógica ffprobe.
- `--dry-run-only` contra o mock: exercita preflight/params (exige o
  suporte a export{} no mock da fatia a15).
- Golden 84: preflight dry_run dos casos no harness (mock idem a15).

## Pendente

Aceite de verdade no binário compilado + arquivo exportado pela GUI
para `--gui-reference` — não rodado aqui (sem build pesado). Se algum
caso falhar só no real (ex.: consumer ignorar width/height, áudio
silencioso não gerado), o relatório do script nomeia caso/campo.
