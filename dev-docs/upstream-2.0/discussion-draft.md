<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Rascunho — discussão pública upstream (NÃO ENVIADO)

Para: issue/discussão no KDE Invent (`invent.kde.org/multimedia/kdenlive`)
e/ou lista do Kdenlive, quando os gates de `readiness.json` §A estiverem
verdes. Placeholders `<...>` precisam de número real antes de enviar —
não enviar com estimativa disfarçada de fato.

---

**Title:** Proposal: headless save, stable clip IDs, and (later) an
opt-in MCP server — from the MCPLive fork

Hi all,

I've been maintaining MCPLive, a fork of Kdenlive that embeds a Model
Context Protocol (MCP) server in the editor, so an AI agent — or any
automation — can open, edit, preview and render real projects through
typed tools, sharing the GUI's undo stack. The project file stays fully
compatible: projects edited through MCP open in stock Kdenlive.

I'm **not** proposing to merge the fork. The fork was built additively
(`src/mcp/`, behind a build option, off by default in the GUI) precisely
so the generic pieces can be proposed one at a time, each useful without
MCP and without AI:

1. **Headless save** — extract the non-dialog save core so tests, batch
   jobs and automation stop dereferencing widgets. `<MR link>`, with
   round-trip tests preserving widget-only data.
2. **Stable IDs** for clips/tracks/bin items, persisted as an MLT
   property stock Kdenlive ignores. Happy to rename to whatever fits
   upstream conventions.
3. Later, if there's appetite: programmatic render with validation,
   headless OTIO, and only then the MCP server itself, behind
   `BUILD_MCP` **off by default**, in slices.

Honest status: `<conformance results, both protocol eras>`,
`<test counts>`, known gaps listed in `<link>`. The server is
`<N>` lines; I understand that's a maintenance commitment, and I'm
offering to own the module. If the answer is "keep it as a fork", that's
a fine outcome too — the small pieces above are the ask, and each stands
on its own.

What I'd value most at this stage: is the direction welcome at all, and
who should review the headless-save slice?

— `<name>`, MCPLive fork maintainer

---

## Notas de envio (apagar antes de enviar)

- Tom: pedido pequeno, prova de boa-fé primeiro, saída honrosa oferecida.
  Nada de "a comunidade pede IA" nem pressão de lançamento 2.0.
- Não anunciar a 2.0 na mesma mensagem. Lançamento é do fork; proposta é
  código genérico. Misturar lê como marketing para revisor voluntário.
- Responder crítica técnica com código/teste, não com roadmap.
