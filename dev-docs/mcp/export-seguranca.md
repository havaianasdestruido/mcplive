# Exportação MCP — segurança (Fase 13, a14)

Auditoria do `render start`/`export{}` da a01 e endurecimento em
`src/mcp/tools/render_tools.cpp` (golden 82). Já existia e foi mantido:
allowed-roots de escrita, overwrite=false por padrão + confirmação,
whitelist de chaves de params (sem `target=`), valores token sem
path/separador/`%placeholder`, socket de progresso `UserAccessOption`,
processos via lista de argumentos (sem shell).

## Buracos fechados

- **Params crus furavam os ranges do `export{}`**: `params.width=999999`,
  `crf=999`, `threads=9999` passavam. Agora `validateParams` aplica os
  mesmos tetos a preset e chamador (width/height/crf/g/ar/ac/threads/
  bf/subq/trellis/qscale/aq/qcomp/r/quality) e bitrate `vb`/`ab` exige
  inteiro puro com sufixo k/M opcional (vb ≤ 1000M, ab ≤ 20M; `0`,
  `-5k`, `1e9`, 30 dígitos recusados). `export.video_bitrate`/
  `audio_bitrate` idem, com erro nomeando o campo.
- **Muxer arbitrário**: `params.f=tee|segment|hls|...` escreveria
  arquivos/streams além do `output_path`. Allowlist de muxers de mídia.
- **`x265-params` escrevia arquivo**: sub-opções como `csv=`/`recon=`
  passavam no token. Só sub-chaves numéricas de rate-control (as que o
  modelo de preset/GUI gera) + `interlace=tff|bff`.
- **`vpre` removido da whitelist** (carrega arquivo de preset do
  encoder pelo nome); `properties` não aceita `.`/`..` (path).
- **Confusão de tipos silenciosa**: `export="reels"`, `platform=42`,
  `width="1920"`, `width=1920.9`, `overwrite="yes"` eram ignorados ou
  truncados. Tipos estritos em export/params/preset/format/overwrite/
  dry_run/from_frame/to_frame, erro ensinando.
- **`output_path`**: diretório, symlink (confirmação nomearia o link,
  o render truncaria o alvo), caracteres de controle e extensão não-
  mídia executável/config (`.desktop`, `.sh`, `.kdenlive`, `.mlt`, …)
  recusados — roots padrão incluem a home, então render não planta
  autostart/script nem sobrescreve o projeto.
- **Socket de progresso** (IPC local sem autenticação): buffer com teto
  de 64 KiB sem mensagem completa, frame/total clampados, erro ≤500
  chars, mensagem não ressuscita job terminal nem troca o socket.
- **Recursos**: teto de 8 renders ativos simultâneos (`too_many_jobs`
  ensinando list/cancel); ffprobe de validação com timeout de 60 s.

## Limites honestos / integração

- Sem build/aceite no binário (só balanceamento + JSON + patch).
- Teto de concorrência é ceiling duro; fila com prioridade (a04) deve
  ficar por baixo dele ao integrar (queued conta como ativo aqui —
  revisar para contar só running+validating se a fila entrar).
- Presets com placeholder `%quality`/`%bitrate` já eram recusados
  antes; presets `properties=lossless/...` (barra) idem — não mudou.
- TOCTOU symlink entre checagem e escrita do processo filho continua
  possível para quem já escreve na pasta; fechar exige abrir o arquivo
  no pai e passar fd, fora do desenho atual do kdenlive_render.
- `confirm_token` no handler continua defesa em profundidade fraca
  (presença de string); quem valida de verdade é o gate em
  `permissions.cpp` (token single-use ligado aos args) — não mexido.
