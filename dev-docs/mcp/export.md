# Exportação via MCP (Fase 13)

`render start` com paridade da tela de exportar da GUI: preset nomeado
ou formato embutido, sobrescritos por `params` (tokens crus, whitelist)
e por `export{}` (opções tipadas, validadas com erro que ensina).
Precedência: `preset`/`format` → `params` → `export` (export vence).
`preset` e `format` são mutuamente exclusivos. Trecho com
`from_frame`/`to_frame` (inclusivos; omitir = timeline inteira).
`dry_run=true` devolve o plano completo (params finais, faixa, total de
frames) sem renderizar — conferir o plano antes de render de verdade.

## `export{}`

| Campo | Exemplo | Vira | Validação |
|---|---|---|---|
| `platform` | `youtube`, `youtube-4k`, `reels`, `tiktok`, `shorts`, `square` | width/height/crf/ab | nome fora da lista ensina os válidos |
| `width`/`height` | 1920/1080 | `width`/`height` | 16–7680 / 16–4320 |
| `fps` | 29.97 | `r` | 1–240 |
| `video_codec` | `libx264`, `libx265`, `libvpx-vp9`, `libaom-av1`, `mpeg4`, `prores_ks`, `copy` | `vcodec` | lista fechada |
| `audio_codec` | `aac`, `libopus`, `libmp3lame`, `pcm_s16le`, `flac`, `copy`, `none` | `acodec` | lista fechada |
| `crf` | 18 | `crf` | 0–51 (18–23 típico) |
| `video_bitrate`/`audio_bitrate` | `12M` / `192k` | `vb`/`ab` | token de encoder puro |
| `sample_rate`/`channels` | 48000/2 | `ar`/`ac` | 8000–192000 / 1–8 |
| `encoder_preset` | `medium` | `preset` | ultrafast…veryslow |
| `gop` | 50 | `g` | 1–1000 |
| `pix_fmt` | `yuv420p` | `pix_fmt` | yuv420p/yuv422p/yuv444p/nv12 |

Plataformas: `youtube` 1920×1080 crf 18, `youtube-4k` 3840×2160 crf 18,
`reels`/`tiktok`/`shorts` 1080×1920 crf 20, `square` 1080×1080 crf 20
(áudio 192k no YouTube, 160k nas demais). Campo individual sobrescreve
a plataforma: `{"platform":"youtube","width":1280}` = 1280×1080.
Chave desconhecida em `export{}` é erro que lista as válidas (token cru
vai em `params`, também whitelist — `target=` e caminhos são recusados,
preset é entrada não confiável).

## Exemplos

```jsonc
// Reels vertical a partir do formato embutido
{"action":"start","output_path":"/videos/reels.mp4","format":"mp4",
 "export":{"platform":"reels"}}

// Preset da GUI com qualidade ajustada, só um trecho
{"action":"start","output_path":"/videos/trecho.mp4","preset":"<nome de render presets>",
 "export":{"crf":18,"fps":30},"from_frame":250,"to_frame":750}

// Conferir o plano sem renderizar
{"action":"start","output_path":"/videos/x.mp4","dry_run":true,
 "export":{"platform":"youtube-4k","encoder_preset":"slow"}}
```

## Job e validação

`start` devolve `job_id` na hora (snapshot imutável, processo
`kdenlive_render` separado; editar pode continuar). `status`/`list`
mostram progresso e, ao concluir, a validação ffprobe do arquivo;
`cancel` aborta. `overwrite=false` é o padrão; sobrescrever exige
confirmação. Depois do render, `render_validate` com `expected`
(width/height/duration_frames/has_audio/has_video) é a conferência
final — render sem validar não é resultado.

## Aceite e estado

Aceite da fase: mesmo projeto exportado pela GUI e pelo MCP com as
mesmas opções, parâmetros ffprobe idênticos —
`tests/mcp/acceptance_export.py` é esse check executável. Goldens:
69 (plataforma inválida ensina) e 81 (dry_run de plataforma, override
de campo, crf fora da faixa e chave desconhecida ensinam). Fatias
irmãs da Fase 13 (presets do usuário, two-pass, fila/prioridade,
validação de codecs, legendas burn/embed, render com proxy) vivem nos
docs `export-*.md` ao lado deste, conforme forem integradas; este
arquivo documenta o núcleo `export{}`.

## Fatias integradas (a02–a11)

Além do núcleo acima, já integrados no mesmo `render start` (detalhe em
cada `export-*.md` ao lado deste arquivo):

- a02 presets do usuário: actions `preset_get`/`preset_save`/`preset_delete`.
- a03 `two_pass` (topo ou `export.two_pass`; exige `video_bitrate`, codec
  x26*/vpx*; passes encadeados no mesmo `job_id`).
- a04 `priority` -100..100 + fila (concorrência 1 por padrão,
  `MCPLIVE_MCP_RENDER_MAX_CONCURRENT=1..8`; fila por fora, passes por dentro).
- a05 validação codec/container: explícito incompatível = erro que ensina,
  herdado de preset = `warnings[]`.
- a06 `audio_enabled`/`video_enabled`/`audio_only`, `audio_quality`,
  `channel_layout`; `audio_codec/video_codec="none"` vira `an/vn=1`.
- a07 trecho por `from/to_seconds`, `from/to_timecode`, `from/to_guide`,
  `guide_range`; capítulos sidecar `chapters_format=youtube|ffmpeg|json`.
- a08 `metadata{}`, `include_project_metadata`, `strip_metadata`,
  `include_timecode` (`meta.attr.*.markup`).
- a09 `hwaccel`, `hw_decode`, `gpu_effects` (crf traduzido por backend).
- a10 `subtitles=burn|embed|none` (embed só mkv).
- a11 `proxy_render` (topo ou `export.proxy_render`).

`warnings[]` é um array só (a05+a06+a09+a11) em dry_run/start/status.
Campos só de render (`two_pass`, `subtitles`, `proxy_render`, `hw_decode`)
não são graváveis em preset: `preset_save` recusa ensinando.
