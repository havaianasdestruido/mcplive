# Validação de codecs/container via MCP (Fase 13, a05)

A GUI recusa preset com `f/vcodec/acodec` não instalados
(`RenderPresetModel::checkPreset`) e restringe codec por container;
`export{}`/`params{}` pulavam tudo e o erro só aparecia dentro do
`kdenlive_render`. Agora `render start` (inclusive `dry_run`) valida
antes, com erro que ensina a correção:

- Codec/formato não instalado (typo) — mesmas listas do `checkPreset`,
  com aliases `aac~libfaac`, `vorbis~libvorbis`.
- Matriz container×codec: mp4/mov/webm/mp3/wav (mkv livre); áudio-only
  com `video_codec` explícito recusa.
- Extensão do `output_path` × container (GUI renomeia; MCP não escreve
  bytes webm num `.mp4` em silêncio).
- Bitrate (`12M`, `192k`; `vb=0` do VP9 ok), faixas de `crf/ar/ac/g`,
  `fps` inclusive fração `30000/1001`.
- Coerência: `crf` em codec sem crf, `copy` + parâmetro de re-encode,
  dimensão ímpar em yuv420p/nv12 (sugere o par vizinho), `prores_ks`
  exige pix_fmt 422.
- `audio_codec=none` vira `an=1` (como a GUI) em vez de `acodec=none`,
  que não é codec MLT; idem `vcodec=none` → `vn=1`. `an/vn` entram na
  whitelist.

Combinação explícita do chamador = erro; a mesma coisa herdada de
preset/default = `warnings[]` em dry_run/start/status, para preset
existente não quebrar. `crf`+`video_bitrate` explícitos = warning de
constrained quality.
