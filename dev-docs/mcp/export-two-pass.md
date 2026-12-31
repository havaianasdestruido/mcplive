# Two-pass via MCP (Fase 13, a03)

Paridade com o checkbox da GUI: `RenderWidget` só habilita two-pass sem
`crf` e com codec `x26*`/`vpx*` (ou param `passes`); `RenderRequest::
setTwoPass(true)` gera 2 jobs — pass 1 para `/dev/null` (`NUL` no
Windows, `fastfirstpass`, sem áudio, log `<output>_2pass.log`) e pass 2
para o arquivo final.

- Uso: `render start two_pass=true export={video_bitrate:"12M"}` ou
  `export={..., two_pass:true}` (os dois juntos precisam concordar).
  Preset com `passes=2`/`pass=2` liga sozinho, como na GUI.
- Erros que ensinam: codec sem two-pass (ex. `prores_ks`, `copy`,
  áudio-only), falta de `video_bitrate` (two-pass é modo bitrate, não
  `crf`; com bitrate o `crf` padrão do formato é removido), token cru
  `params.pass/passes/passlogfile/fastfirstpass` (quem gerencia é o
  renderer).
- Execução encadeada no mesmo `job_id`: pass 1 → pass 2, progresso
  0–50/50–100 (progresso do pass 1 chega com url `/dev/null`, mesmo caso
  especial da GUI), `current_pass/total_passes/two_pass` em
  status/list, validação ffprobe só depois do pass 2, cancel não
  encadeia, falha nomeia o pass. `dry_run` mostra `pass1_output` e
  `pass_log`.
- Antes desta fatia o MCP rodava só `renderJobs.front()` — com two-pass
  isso seria o pass 1 para `/dev/null` e validação de arquivo ausente.
