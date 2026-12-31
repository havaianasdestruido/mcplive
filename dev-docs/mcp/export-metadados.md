# Exportação via MCP — metadados (Fase 13 a08)

Paridade com o checkbox de metadados da GUI (`export_meta`): os
`meta.attr.<nome>.markup` do projeto entram nos params do consumer
MLT/avformat e viram tags do container.

| Campo em `export` | Efeito |
|---|---|
| `include_project_metadata:true` | insere `doc->metadata()` (só chaves `meta.attr.*.markup` não vazias) |
| `metadata{title,author,artist,copyright,year,date,comment,description,genre,album,language}` | `meta.attr.<campo>.markup`; sobrescreve o projeto por chave |
| `metadata.custom{nome:valor}` | tag arbitrária, nome `[A-Za-z][A-Za-z0-9_.-]*` |
| `strip_metadata:true` | remove todo `meta.attr.*` herdado de preset/projeto; conflita com os dois acima |
| `include_timecode:true` | `meta.attr.TIMECODE.markup` se o offset da timeline > 0 (como a GUI) |

Validação que ensina: campo desconhecido lista os válidos, valor vazio
manda omitir, `year` tem que ser 4 dígitos (número ou string),
`custom` com nome inválido recusa. Valores são texto livre (espaço
pode — viram atributo XML do consumer), 1..512 chars, sem caracteres
de controle/newline. A whitelist de params aceita só o padrão
`meta.attr.*.markup`; `target=` e afins continuam recusados.

`dry_run`/start/status trazem `metadata{...}` com nomes amigáveis. A
validação ffprobe traz `metadata_tags` (tags reais do formato) e
`metadata_match` por chave (author casa com artist); container que
renomeia/descarta tag aparece no match, mas não reprova o render.

Pendente: aceite no binário conferindo tags em mp4/mkv/mp3 (cada
container mapeia diferente). Golden 76.
