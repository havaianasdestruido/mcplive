<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Anúncio — MCPLive 2.0 (rascunho, não publicar sem os gates do README)

## Versão longa — pt-BR

**MCPLive 2.0: o editor de vídeo para humanos e agentes editarem juntos**

O MCPLive é um fork do Kdenlive com um servidor MCP (Model Context
Protocol) nativo, dentro do editor. Nada de script externo mexendo em XML
por fora: o agente abre o projeto de verdade, corta, aplica efeitos,
olha um frame real para conferir o que fez, renderiza e valida a saída —
e cada passo dele é um passo de undo nomeado, que você desfaz com Ctrl+Z.

Na 2.0, o MCPLive vira app próprio: instala lado a lado com o Kdenlive
em Linux, Windows e macOS `<links de download>`, com o modo agêntico ao
vivo no centro — você vê o cursor do agente trabalhando na janela,
vários agentes podem atuar em tracks diferentes, e humano e agente
editam o mesmo projeto sem se atropelar. Completam o lançamento o
catálogo de modelos de IA com download dentro do editor, mídia stock com
licença clara direto para o bin, scripts Python no editor, presets de
exportação por plataforma e benchmark público por release.

Segurança continua sendo o padrão, não o extra: MCP desligado até você
ligar, permissões por modo, pastas permitidas explícitas, confirmação
para ação destrutiva, auditoria completa e telemetria **só** se você
optar — desligada por padrão, com preview do que sairia.

O arquivo continua sendo `.kdenlive`: projeto editado no MCPLive abre no
Kdenlive normal. Software livre (GPL), como o upstream de onde veio.

`<link site>` · `<link release>` · `<link quickstart>`

## Long version — EN

**MCPLive 2.0: the video editor built for humans and agents editing together**

MCPLive is a Kdenlive fork with a native MCP (Model Context Protocol)
server inside the editor. No external script poking at XML: the agent
opens the real project, cuts, applies effects, looks at an actual frame
to check its work, renders and validates the output — and every step is
a named undo step you can take back with Ctrl+Z.

With 2.0, MCPLive becomes its own app: installs side by side with
Kdenlive on Linux, Windows and macOS `<download links>`, with live
agentic mode at the center — watch the agent's cursor work in the
window, run several agents on different tracks, and edit the same
project together without stepping on each other. The release also adds
an in-editor AI model catalog, clearly-licensed stock media straight
into the bin, Python scripts inside the editor, per-platform export
presets and a public per-release benchmark.

Safety stays the default, not an add-on: MCP is off until you turn it
on, permission modes and explicit allowed folders, confirmation for
destructive actions, a full audit log, and telemetry **only** if you
opt in — off by default, with a preview of exactly what would be sent.

Projects stay `.kdenlive` files and open in stock Kdenlive. Free
software (GPL), like the upstream it comes from.

`<site link>` · `<release link>` · `<quickstart link>`

## Versão curta (release notes / topo do README)

MCPLive 2.0 — fork do Kdenlive com MCP nativo: agente e humano editando
o mesmo projeto, ao vivo, com o mesmo undo. App próprio para
Linux/Windows/macOS, modelos de IA e stock dentro do editor, exportação
por plataforma. MCP desligado por padrão; arquivo compatível com o
Kdenlive normal. `<link>`
