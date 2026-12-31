# Exportação via MCP — áudio (Fase 13 a06)

Paridade com a tela de exportar (`renderwidget`): caixas de áudio/vídeo,
presets só-áudio e canais do projeto.

| Campo em `export` | Vira | Regra |
|---|---|---|
| `audio_enabled:false` ou `audio_codec:"none"` | `an=1 audio_off=1`, remove acodec/ab/aq/ar/ac | conflito com bitrate/quality/sample_rate/channels/layout ensina |
| `video_enabled:false`, `video_codec:"none"` ou `audio_only:true` | `vn=1 video_off=1`, remove vcodec/crf/vb/width/height/r/pix_fmt/preset/g | conflito com campos de vídeo ensina |
| ambos desligados | erro | mesma regra da GUI |
| `audio_quality` (-1..10) | `aq`, remove `ab` | exclui `audio_bitrate`; vorbis maior=melhor, mp3 menor=melhor |
| `channel_layout` mono/stereo/2.1/5.1/7.1 | `ac` 1/2/3/6/8 | tem que concordar com `channels` |
| `sample_rate` | `ar` | só taxas padrão (44100/48000 típicas) |
| `audio_codec` | `acodec` | + pcm_s24le/pcm_f32le/ac3/libvorbis/alac |

Sem `ac`/`channels` no preset, entra `channels` do projeto
(`pCore->audioChannels()`), como a GUI. Master mutado gera `warnings[]`
(a GUI pergunta; o MCP avisa e segue). Áudio desligado em container
mp3/wav é erro; só-áudio em container de vídeo é warning.

`dry_run`/start/status trazem `audio{enabled,video_enabled,codec,
bitrate|quality,sample_rate,channels}` e `warnings[]`. A validação
ffprobe ganha `has_audio/has_video`, codec/sample_rate/channels/layout
do áudio; stream desligado mas presente reprova, áudio esperado mas
ausente só avisa (timeline pode não ter trilha de áudio).

Pendente: aceite no binário (só-áudio mp3, sem-áudio mp4, 5.1) e
stems por trilha (`setAudioFilePerTrack` gera vários jobs — depende da
integração fila/two-pass a03/a04). Golden 74.
