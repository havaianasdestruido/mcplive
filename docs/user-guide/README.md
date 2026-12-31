<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Guia do usuário — MCPLive

Para quem edita vídeo (não para quem desenvolve o fork; isso é
[`dev-docs/`](../../dev-docs/)). O MCPLive é o Kdenlive com um servidor MCP
nativo: tudo que você já sabe do Kdenlive continua valendo, e um agente de
IA (Claude Code, Codex, Cursor, VS Code…) pode editar o mesmo projeto com
você, com o mesmo Ctrl+Z.

## Por onde começar

1. [Primeiros passos](getting-started.md) — instalar/compilar, ligar o MCP,
   conectar o cliente e fazer a primeira edição pedindo em linguagem natural.
2. [Editando com o agente](editing-with-agent.md) — o fluxo do dia a dia:
   pedir, ver o preview, desfazer, corrigir; o que pedir bem e o que não
   delegar.
3. [Segurança e permissões](safety-and-permissions.md) — o que o agente pode
   e não pode fazer, pastas permitidas, confirmações e como cortar o acesso.
4. [Problemas comuns](troubleshooting.md) — cliente não conecta, agente
   "não vê" arquivo, conflito de revisão, render que falha.

## Estado do produto (leia antes de prometer algo a alguém)

Hoje o núcleo MCP está no repositório (Fases 0–7 do `PLAN.md`) e o binário
ainda se chama `kdenlive`, compilado a partir do código. A **2.0** (Fase 20)
é o lançamento em preparação: app próprio instalável ao lado do Kdenlive,
releases Linux/Windows/macOS, modo agêntico ao vivo, catálogo de modelos de
IA, mídia stock e presets de exportação. Este guia descreve o que já existe
e marca explicitamente o que ainda é 2.0 — se um passo aqui pedir terminal,
é porque o instalador ainda não chegou, não porque o produto final peça.

Referência técnica completa das tools:
[`dev-docs/mcp/tools-reference.md`](../../dev-docs/mcp/tools-reference.md).
Quickstart de 5 minutos:
[`dev-docs/mcp/quickstart.md`](../../dev-docs/mcp/quickstart.md).
