<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Documentação MCP do mcplive — índice

Índice de `dev-docs/mcp/`. Usuário final: comece pelo
[guia do usuário](../../docs/user-guide/README.md). Desenvolvedor/integrador:
comece pelo quickstart e pela referência de tools.

## Começar

- [quickstart.md](quickstart.md) — agente editando em 5 minutos (build,
  modos, primeira edição).
- [build.md](build.md) — dependências e onde os pacotes das distros ficam
  aquém (Qt ≥ 6.10, KF ≥ 6.21, MLT ≥ 7.42).
- [clients.md](clients.md) — matriz de clientes (Claude Code, Codex, Cursor,
  VS Code, Claude Desktop): config e manias de cada um.
- [mcplive-2.0.md](mcplive-2.0.md) — o que a 2.0 muda/não muda para quem
  integra via MCP, e o estado honesto de cada frente.

## Referência

- [tools-reference.md](tools-reference.md) — catálogo gerado das tools
  (`scripts/gen-tools-reference.py`; não editar à mão). O `tools/list` de um
  servidor rodando é a verdade final.
- [effects.md](effects.md) — efeitos, transições, keyframes, títulos,
  legendas e áudio (Fase 4).
- [perception.md](perception.md) — preview, contact sheet, waveform, QC,
  workflows e prompts (Fase 5).
- [render.md](render.md) — render/jobs/Tasks, OTIO e transcrição (Fase 6).
- [gui.md](gui.md) — MCP ao vivo na GUI: bridge, discovery, autenticação,
  corrida humano×agente (Fase 3).

## Segurança e conformidade

- [security.md](security.md) — modelo de segurança completo: permissões,
  roots, confirmação destrutiva, auditoria, HTTP loopback+token.
- [conformance.md](conformance.md) — baseline da suíte oficial de
  conformidade MCP e como ela roda em CI.

## Decisões e spikes (histórico que ainda vale)

- [branding.md](branding.md) — por que o binário continua `kdenlive` (Fase 7)
  e em que condições revisitar — a 2.0 é uma dessas condições; ver
  [mcplive-2.0.md](mcplive-2.0.md).
- [upstream-proposal.md](upstream-proposal.md) — o que do fork é genérico
  para propor ao Kdenlive upstream.
- `spike-save-headless.md`, `spike-stable-ids.md`,
  `spike-http-transport.md` — investigações da Fase 0 que fundamentam save
  headless, IDs persistentes (`kdenlive:mcp_id`) e o transporte HTTP.

## Convenções desta documentação

- Tempo é frame inteiro na fps racional do projeto; IDs são strings
  prefixadas estáveis (`clip:`, `track:`, `bin:`, `sequence:`, `effect:`,
  `composition:`).
- Protocolo dual-era: modern `2026-07-28`, legacy `2025-11-25` (aceita
  `2025-06-18`/`2025-03-26`), negociado por conexão.
- Número de tools citado em prosa envelhece: conferir
  `tools-reference.md`/`tools/list` antes de republicar qualquer contagem.
  (Na escrita deste índice: referência gerada diz 43; o README raiz diz 35 —
  divergência conhecida, corrigir o README, não a referência.)
