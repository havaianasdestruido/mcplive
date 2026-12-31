<!--
SPDX-FileCopyrightText: 2026 MCPLive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Organizar o bin (`organize-bin`)

Script da biblioteca da Fase 18 que monta um **plano de organização e
renomeação do bin** agrupando os clips por **tipo**, **data** e/ou
**duração**, com renomeação por template. Tudo é configurável (32
parâmetros, descritos em [`manifest.json`](manifest.json)).

## A regra de segurança (leia primeiro)

- O modo padrão é **sempre dry-run**: o script só produz o plano em JSON.
  Nada é movido, renomeado ou apagado.
- Mover arquivos no disco é **opt-in duplo**: o plano precisa ter sido
  gerado com `move_files: true` **e** a aplicação exige
  `--apply --confirm <plan_id>`, onde `plan_id` é o hash (sha256) do
  conteúdo do plano. Sem o token exato, o script recusa (exit 3) e não
  toca em nada. Se o plano for editado depois de gerado, o hash não
  confere e a aplicação é recusada — gere um plano novo.
- Aplicar **nunca sobrescreve**: se qualquer destino já existir, a
  pré-validação inteira falha antes de mover o primeiro arquivo.
- Antes de mover, um **log de desfazer** em JSON (`from`/`to` de cada
  movimento) é gravado; se algo falhar no meio, o processo para no
  primeiro erro e o log cobre o que já foi movido.
- Mudanças **virtuais** do bin (pasta do bin e nome de exibição) nunca são
  aplicadas por este script standalone: no resultado do `--apply` elas
  voltam em `virtual_bin_changes` para o editor/MCP aplicarem com undo
  transacional. Este script **não edita arquivos `.kdenlive`**.

## Uso rápido

```sh
# 1) Só o plano (dry-run), varrendo uma pasta de mídia:
python3 organize_bin.py --scan-dir ~/Videos/brutos

# 2) Plano a partir da lista de clips do bin (JSON), agrupando por
#    tipo + mês + faixa de duração e renomeando com índice:
python3 organize_bin.py --input clips.json \
    --group-by type,date,duration --date-granularity month \
    --rename-template '{date}_{type}_{index}_{name}' \
    --output plano.json

# 3) Conferiu o plano? Aplique com o plan_id que veio nele:
python3 organize_bin.py --apply --plan plano.json --confirm <plan_id>
```

Sem `--move-files` no passo 2, o passo 3 não move arquivo nenhum: só
devolve as mudanças virtuais do bin para o editor/MCP.

## Entrada

Uma das três formas:

| Forma | Descrição |
|---|---|
| `--input clips.json` | Lista JSON de clips, ou `{"clips": [...]}` |
| `--input -` | O mesmo JSON via stdin (útil para MCP/pipe) |
| `--scan-dir PASTA` | Varre uma pasta; só extensões de mídia conhecidas entram. Duração via `ffprobe` se disponível (`probe_duration`) |

Campos aceitos por clip (todos opcionais, exceto `name` ou `path`):
`id`/`clip_id`, `name`, `path`/`file`/`resource`, `type`/`kind`
(`video`, `audio`, `image`, `title`, `subtitle`, `sequence`, `other`;
sem tipo, deduz da extensão), `duration_seconds`/`duration` (segundos,
`"1m30s"` ou `"HH:MM:SS"`), `recorded_at`/`created_at`/`modified_at`
(ISO-8601 ou epoch), `bin_folder`/`folder`, `width`, `height`, `fps`.

## Saída: o plano (dry-run)

JSON determinístico (mesma entrada + mesmos parâmetros = mesmo
`plan_id`):

```jsonc
{
  "schema_version": 1,
  "script": "organize-bin",
  "dry_run": true,
  "plan_id": "<sha256 de parâmetros + ações>",
  "parameters": { /* parâmetros efetivos usados */ },
  "summary": { "total_clips": 4, "planned": 4, "changed": 4,
               "skipped": 0, "collisions_resolved": 1,
               "by_type": {"video": 2}, "by_folder": {"Vídeo/2026-12": 2},
               "moves_files": false },
  "actions": [{
    "clip_id": "a", "type": "video", "duration_seconds": 95,
    "date": "2026-12-20T10:00:00",
    "current_name": "praia", "proposed_name": "2026-12_video_001_praia",
    "current_bin_folder": "", "proposed_bin_folder": "Vídeo/2026-12",
    "source_path": "/midia/praia.mp4", "proposed_path": null,
    "changed": true,
    "reasons": ["pasta do bin: '/' -> 'Vídeo/2026-12'", "nome: ..."]
  }],
  "skipped": [ /* clips filtrados ou pulados por colisão, com o motivo */ ],
  "warnings": [],
  "apply": { "requires_confirmation": true, "how": "...", "note": "..." }
}
```

`proposed_path` só aparece quando `move_files: true`. Com
`target_root` vazio, os níveis do agrupamento viram subpastas dentro da
pasta atual de cada arquivo; com `target_root` preenchido, a pasta
virtual inteira é reproduzida sob essa raiz.

## Parâmetros

Passe por arquivo (`--params parametros.json`, objeto JSON) e/ou pelos
atalhos de CLI (que sobrescrevem o arquivo). Parâmetro desconhecido é
erro (exit 2), nunca ignorado em silêncio. A fonte de verdade é o
[`manifest.json`](manifest.json) — a tabela abaixo resume:

### Agrupamento

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `group_by` | `["type", "date"]` | Níveis de pasta, na ordem: `type`, `date`, `duration`. `[]` = não agrupar |
| `root_folder` | `""` | Pasta virtual raiz dos grupos (`""` = raiz do bin) |
| `keep_current_folder` | `false` | Usar a pasta atual de cada clip como prefixo em vez de `root_folder` |
| `type_labels` | `Vídeo`, `Áudio`, … | Rótulo da pasta de cada tipo (mescla com os padrões) |
| `date_granularity` | `month` | `day` → `2026-12-29`, `month` → `2026-12`, `year` → `2026` |
| `date_source` | `auto` | `auto` (recorded → created → modified → mtime), ou force `recorded`/`created`/`modified`/`file_mtime` |
| `unknown_date_label` | `sem-data` | Pasta de quem não tem data |
| `duration_thresholds` | `[10, 60, 300]` | Limites das faixas, em segundos, crescentes |
| `duration_labels` | `curta (<10s)`, … | Rótulo de cada faixa (`len(thresholds) + 1` itens) |
| `unknown_duration_label` | `sem-duração` | Pasta de quem não tem duração |

### Renomeação

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `rename_template` | `""` (não renomeia) | Ex.: `{date}_{type}_{index}_{name}`. Placeholders: `{name}` `{type}` `{date}` `{duration}` `{index}` `{ext}` `{width}` `{height}` `{fps}`; `{index:03d}` aceita formato numérico |
| `duration_format` | `compact` | `{duration}` como `1m30s` (`compact`), `90s` (`seconds`) ou `01:30` (`clock`) |
| `sort_by` / `sort_reverse` | `date` / `false` | Ordenação que define `{index}`: `name`, `date`, `duration`, `type`, `path` |
| `index_start` / `index_padding` | `1` / `3` | Primeiro `{index}` e zeros à esquerda (`001`) |
| `name_case` | `keep` | `keep`, `lower`, `upper`, `title` |
| `name_separator` | `" "` | Troca espaços por `" "`, `"_"` ou `"-"` |
| `strip_accents` | `false` | Remove acentos do nome proposto |
| `max_name_length` | `0` | Teto do nome (sem extensão); `0` = sem limite |

Nomes propostos são sempre saneados: separadores de caminho e caracteres
de controle viram `-`, espaços repetidos colapsam.

### Filtros, colisão e movimento

| Parâmetro | Padrão | O que faz |
|---|---|---|
| `include_types` / `exclude_types` | `[]` | Só estes tipos / nunca estes tipos (excluir vence) |
| `include_extensions` / `exclude_extensions` | `[]` | Idem por extensão, ex.: `[".mp4", ".mov"]` |
| `collision_policy` | `suffix` | Nome repetido na mesma pasta: `suffix` (`praia (2)`), `skip` (pula e registra) ou `error` (aborta o plano) |
| `collision_case_insensitive` | `true` | `Praia` e `praia` contam como o mesmo nome |
| `move_files` | `false` | Inclui movimento no disco no plano (aplicar ainda exige `--confirm`) |
| `target_root` | `""` | Raiz de destino dos arquivos movidos |
| `scan_recursive` / `probe_duration` / `follow_symlinks` | `true` / `true` / `false` | Comportamento da varredura `--scan-dir` |
| `include_timestamp` | `false` | Inclui `generated_at` no plano (fora do `plan_id`) |

### Atalhos de CLI

`--group-by type,date,duration`, `--root-folder`, `--keep-current-folder`,
`--date-granularity`, `--date-source`, `--duration-thresholds 10,60,300`,
`--duration-labels 'curta;média;longa;muito longa'`, `--rename-template`,
`--sort-by`, `--sort-reverse`, `--index-start`, `--index-padding`,
`--name-case`, `--name-separator`, `--strip-accents`, `--max-name-length`,
`--include-types`, `--exclude-types`, `--include-extensions`,
`--exclude-extensions`, `--collision-policy`, `--move-files`,
`--target-root`, `--no-probe-duration`, `--no-scan-recursive`,
`--output`, `--compact`. Veja `python3 organize_bin.py --help`.

## Aplicar um plano

```sh
python3 organize_bin.py --apply --plan plano.json --confirm <plan_id> \
    [--undo-log caminho/undo.json]
```

Resultado em JSON: `applied`, `moved_files` (`from`/`to`), `errors`,
`undo_log` e `virtual_bin_changes` (pasta/nome propostos de cada clip
alterado, para o editor/MCP aplicarem com undo). Sem `--undo-log`, o log
vai para `./organize-bin-undo-<início-do-plan_id>.json` — só quando há
arquivo para mover.

Códigos de saída: `0` ok · `2` erro de validação/uso · `3` confirmação
ausente/errada (nada movido) · `4` aplicação recusada na pré-validação
ou falhou no meio (consulte o undo log).

## Exemplos de parâmetros (`--params`)

Só por duração, com faixas próprias, sem renomear:

```json
{
  "group_by": ["duration"],
  "duration_thresholds": [30, 120],
  "duration_labels": ["take curto", "take médio", "take longo"]
}
```

Arquivamento por ano/mês movendo os arquivos para um HD externo
(o plano continua dry-run até o `--confirm`):

```json
{
  "group_by": ["date", "type"],
  "date_granularity": "month",
  "rename_template": "{date}_{index}_{name}",
  "name_separator": "_",
  "strip_accents": true,
  "move_files": true,
  "target_root": "/mnt/arquivo/midia"
}
```

## Testes

```sh
cd data/scripts/organize-bin
python3 -m unittest -v
```

Cobrem agrupamento por tipo/data/duração, template e colisões, filtros,
determinismo do `plan_id`, dry-run que não move nada, recusa sem
confirmação, aplicação com confirmação + undo log, nunca sobrescrever,
plano adulterado e o fluxo completo pela CLI. Somente biblioteca padrão;
`ffprobe` é opcional e só é chamado ao varrer pasta com
`probe_duration: true`.
