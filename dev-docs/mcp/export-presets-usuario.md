# Presets do usuário via MCP (Fase 13, a02)

Paridade com o diálogo de presets da GUI (`RenderPresetDialog` +
`RenderPresetRepository::savePreset/deletePreset`, arquivo
`customprofiles.xml` no AppLocalData `export/`):

- `render action=presets` — agora cada item traz `editable`,
  `install_type` (`builtin|download|custom`) e `custom`.
- `render action=preset_get name=...` — params/extensão/grupo/tipo.
  Leitura (permitido em modo ReadOnly).
- `render action=preset_save name=...` — cria preset custom a partir de
  `from_preset` (clone), `params{}` e/ou `export{}` (mesma precedência do
  `start`), com `extension`/`group` opcionais e `dry_run`. Exige projeto
  aberto (validação de codec usa o perfil do projeto, como na GUI).
  Nome já existente: erro que ensina `replace=true`; `replace` só
  sobrescreve preset `custom` e exige confirmação (destrutivo).
  Params são tokens concretos validados pela whitelist — placeholders da
  GUI (`%bitrate`, `%quality`) são recusados.
- `render action=preset_delete name=...` — só preset `custom`, com
  confirmação (destrutivo). Builtin é read-only na GUI; download é do
  KNewStuff (o `deletePreset` upstream nem o removeria de verdade).

Detalhe de segurança: `savePreset(editMode=false)` abre `QInputDialog`
modal se o nome colide em `customprofiles.xml` — travaria o servidor
headless. A fatia confere existência (inclusive nome presente no XML mas
não carregado) antes e usa `editMode=true` no replace, sem diálogo.
