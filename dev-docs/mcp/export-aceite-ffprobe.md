# Aceite da exportação GUI × MCP com ffprobe (Fase 13 a12)

Aceite do PLAN (Fase 13): exportar o mesmo projeto pela GUI e pelo MCP
com as mesmas opções e conferir parâmetros ffprobe idênticos. O script
`tests/mcp/acceptance_export.py` (stdlib, precisa de `ffprobe`) é a
forma executável disso — substitui o esqueleto da a01.

## Modos

```sh
# 1. Comparar dois arquivos já exportados (GUI × MCP)
acceptance_export.py --gui-output gui.mp4 --mcp-output mcp.mp4

# 2. Produzir o lado MCP dirigindo o servidor e comparar
acceptance_export.py --server "kdenlive --mcp" \
    --project projeto.kdenlive --mcp-output /tmp/mcp.mp4 \
    --export '{"platform":"reels"}' --gui-output gui.mp4
#    --media clip.mp4 monta projeto de um clipe; --preset/--format/
#    --from-frame/--to-frame espelham o render start;
#    --dry-run-only imprime o plano sem renderizar.

# 3. Expectativas num arquivo só
acceptance_export.py --mcp-output mcp.mp4 \
    --expect width=1080,height=1920,video_codec=h264,fps=30
```

## O que é comparado

Família do container, nº de streams, nº de streams de legenda, duração
(tolerância máx(0,15s, 1 frame)), e por tipo de stream: codec,
width/height, fps (racional exato + valor com tolerância 0,01), pix_fmt,
sample_rate, channels. Bitrate/tamanho são reportados no
`--report-json`, mas **não** exigidos iguais: threading do encoder faz
variar até GUI × GUI. Saída 0 = tudo bate, 1 = parâmetro difere (linhas
`FAIL`), 2 = erro de uso/ambiente (sem ffprobe, servidor morreu etc.).

## Estado

Testado nesta fatia sem binário: par idêntico gerado por ffmpeg (20/20
checks, saída 0), par divergente (6 FAIL, saída 1), arquivo ausente
(saída 2) e `--expect`/`--report-json`. Pendente: rodar o modo 2 contra
o binário real e o par GUI×MCP de verdade — é o aceite que fecha a
Fase 13. Golden 80 fixa `render_validate expected` (certo × errado) no
dataset, a metade em-protocolo do mesmo aceite.
