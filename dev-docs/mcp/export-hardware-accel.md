# Exportação via MCP — hardware accel (Fase 13 a09)

Paridade com os presets de hardware da GUI (`data/profiles.xml`:
NVENC/VAAPI/AMF/QSV/VideoToolBox) e a detecção do wizard
(`KdenliveSettings::supportedHWCodecs`).

`export.hwaccel`: `none|auto|nvenc|vaapi|qsv|amf|videotoolbox`.
A família vem do codec efetivo (libx264→h264, libx265→hevc,
libaom-av1→av1, libvpx-vp9→vp9) e vira `<família>_<backend>`
(ex.: `h264_nvenc`). Família sem encoder no backend (vp9 no nvenc,
av1 no videotoolbox) ensina. `auto` escolhe o primeiro encoder
**detectado** pelo wizard para a família; sem detecção, erro ensina
(rodar wizard, nomear backend, ou software). Backend nomeado sem
estar na lista detectada gera `warnings[]`, não erro (lista pode estar
velha/headless) — o render falha se a máquina não aguentar.

Rate control traduzido como nos presets da GUI, `crf` nunca vaza:

| Backend | Com `crf` | Sem crf/bitrate |
|---|---|---|
| nvenc | `rc=constqp vqp=crf vq=crf` | erro ensina |
| vaapi/amf | `vq=crf video_global_quality=crf`, `pix_fmt=nv12` padrão | erro ensina |
| qsv | `qscale=crf`; hevc ganha `load_plugin=hevc_hw vtag=hvc1` | erro ensina |
| videotoolbox | exige `video_bitrate` (preset GUI é ABR), `pix_fmt=yuv420p` padrão | erro ensina |

`video_codec` também aceita os encoders hw direto (h264_nvenc etc.) e
`pix_fmt` ganha `p010le` (HEVC 10-bit). Whitelist ganha
`rc/vqp/vq/video_global_quality/vbr/vtag/load_plugin/glsl.`.

`export.hw_decode`: `vaapi|nvdec|cuda|qsv|videotoolbox|d3d11va|dxva2|
none|true|false` — vira `MLT_AVFORMAT_HWACCEL` só neste job
(`none/false` limpa o herdado das settings; `true` exige decoder
configurado). `export.gpu_effects:true` = `glsl.=1` (Movit, como a GUI
com gpu_accel ligado; desligado nas settings gera warning).

`dry_run`/start/status trazem `hardware{encoder,hardware_encoder,
detected_encoders,hw_decode,gpu_effects}` e `warnings[]`.

Pendente: aceite em máquina com GPU (cada backend), VAAPI com device
não-padrão (`vaapi_device` é path, fora da whitelist de propósito).
Golden 77.
