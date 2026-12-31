<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Exemplos e templates (Fase 20)

Ponto de partida pra quem baixa o MCPLive 2.0: templates de projeto
(`templates.json`) e receitas de agente (`agent-recipes.md`) usando só
tools que já existem (referência em `dev-docs/mcp/tools-reference.md`).
Nenhum exemplo exige terminal além de conectar o cliente MCP
(`dev-docs/mcp/quickstart.md`) nem mídia com licença duvidosa — mídia de
exemplo, quando entrar, tem que ser própria ou CC0 com crédito no arquivo.

- `templates.json` — 4 templates (vertical curto, YouTube horizontal,
  podcast com cortes, legenda karaokê): perfil, tracks, loudness alvo e
  preset de exportação correspondente (fatia a10).
- `agent-recipes.md` — pedidos prontos pra colar no agente, cada um com
  as tools envolvidas, onde entra dry-run/confirmação e como conferir o
  resultado (preview/QC/validação), não só "pronto".
- `validate_examples.py` — confere o JSON (ids únicos, tracks ≥1,
  referências de preset conhecidas). Sem build, sem rede.
