# Exportação MCP — testes (Fase 13, a15)

Cobertura do `export{}` da a01 sem precisar do binário compilado:

- `tests/mcp/mock_server.py`: mock passa a espelhar
  `applyExportOptions`/`validateParams` do `render_tools.cpp`
  (plataformas, ranges, enums, chave desconhecida ensinando, defaults
  de `format`, precedência format < params < export, whitelist sem
  `target=`, token sem path/`%placeholder`). Schema da tool `render`
  no mock ganha `format`/`params`/`export`. `dry_run` devolve
  `params`/`preset` como o servidor real; start real do mock também
  valida antes de criar o job.
- `tests/mcp/test_export_options.py`: matriz table-driven de 43 casos
  contra o mock (todas as plataformas, cada campo tipado, bounds,
  enums ensinando, formatos, precedência, recusas da whitelist).
  `--server "cmd..."` roda contra outro servidor MCP (no real, o
  dry_run exige projeto com duração na timeline).
- `tests/mcp/golden/83-export-matrix.json`: subconjunto que tem que
  bater no mock **e** no servidor real (importa/insere clipe p/ o
  dry_run real ter duração), no harness existente.

Rodado: `test_export_options.py` 43/43; harness só no caso 83 e
selftest completo (ver REPORT). Sem build do C++.

Limites: o mock é espelho manual — se `applyExportOptions` mudar
(ex.: fatias a05/a06/a09 mexem em codec/áudio/hwaccel, a14 aperta
tipos/bitrate), atualizar mock+matriz junto, senão o teste pinna o
contrato velho. Aceite no binário real continua pendente (a16).
