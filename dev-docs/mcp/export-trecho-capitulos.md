# Exportação via MCP — trecho e capítulos (Fase 13 a07)

Trecho (`render start`), paridade com zona/guias da GUI — um campo por
ponta (vários só se concordarem a ±1 frame, senão erro ensina):

| Campo | Semântica |
|---|---|
| `from_frame`/`to_frame` | frames, `to` inclusivo (já existia) |
| `from_seconds`/`to_seconds` | segundos; `to` **exclusivo** (`[from,to)`) |
| `from_timecode`/`to_timecode` | `SS`, `MM:SS`, `HH:MM:SS`, `HH:MM:SS:FF` no fps do projeto; `to` inclusivo |
| `from_guide`/`to_guide` | comentário da guia ou `guide:<frame>`; guia com duração no `to` renderiza até o fim dela |
| `guide_range` | guia com duração cuja faixa é o trecho inteiro (guia pontual ensina a usar from/to_guide) |

Guia inexistente/ambígua lista as disponíveis. `dry_run` traz
`range{from/to_frame,from_seconds,to_seconds_exclusive,duration_seconds,fps}`.

Capítulos a partir das guias dentro do trecho, rebaseados para 0
(mesmos formatos do `ExportGuidesDialog` da GUI):

- `chapters_format`: `youtube` (linhas `M:SS título` + warnings das
  regras do YouTube: começar em 0:00, ≥3 capítulos, ≥10s cada),
  `ffmpeg` (`;FFMETADATA1`, TIMEBASE do perfil, título escapado),
  `json`, `none`.
- `chapters_category`: tipo/categoria da guia (-1 = todas).
- `chapters_path`: padrão ao lado da saída
  (`.chapters.txt`/`.ffmetadata`/`.chapters.json`); respeita
  allowed-roots e `overwrite`.
- Sem guia no trecho = erro que ensina (nada de sidecar vazio).
- O sidecar só é escrito **depois** que o ffprobe valida o render
  (`validation.chapters_written`); render falho não deixa capítulo
  órfão. Falha ao escrever o sidecar não reprova o render, mas aparece
  em `validation.chapters_error`. Capítulos não são embutidos no
  container: o consumer avformat do MLT não tem parâmetro de lista de
  capítulos (o sidecar ffmpeg serve para mux posterior).

Pendente: aceite no binário, multi-export por seção de guia
(`setGuideParams` gera vários jobs — integração com fila/two-pass
a03/a04). Golden 75.
