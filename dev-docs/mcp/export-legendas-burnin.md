# Legendas na exportação (Fase 13 a10)

`render start` aceita `export.subtitles`:

| Valor | Efeito | GUI |
|---|---|---|
| `burn` (padrão) | legendas renderizadas na imagem (filtro de legenda do snapshot) | exportar sem marcar embed |
| `embed` | faixa de legenda soft embutida, **só matroska/mkv** | checkbox "embed subtitles" (só habilitado em mkv) |
| `none` | render sem legendas, cues do projeto intactas | — (novo; ver `additions.md`) |

Regras que ensinam no erro (valem também em `dry_run`):

- `embed` fora de mkv → erro nomeando `format=mkv` ou `burn`.
- `burn`/`embed` explícito sem legendas no projeto → erro `no_subtitles`
  (adicionar/importar com a tool `subtitles`, ou usar `none`). Omitir
  `export.subtitles` nunca erra: é o comportamento antigo.
- `burn`/`embed` em formato só-áudio (`mp3`/`wav`) → erro.
- Valor fora de `burn|embed|none` → erro com os válidos.

`dry_run`, `start`, `status` e `list` reportam `subtitles` (modo do job);
`dry_run` também reporta `has_subtitles`. No `embed`, o arquivo `.srt`
temporário e o mux são o caminho upstream existente
(`RenderRequest::setEmbedSubtitles` + `kdenlive_render --subtitle`);
no `none`, `setDisableSubtitles` desliga o filtro só no snapshot.

Aceite pendente no binário: projeto com cues → `burn` (conferir frame),
`embed` em mkv (ffprobe mostra stream `subtitle`), `none` (sem legenda
no frame e sem stream). Golden 78 cobre dry_run/erros.
