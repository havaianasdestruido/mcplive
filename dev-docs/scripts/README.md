<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Scripts Python do MCPLive — visão geral

Duas famílias, estados diferentes. Não confundir:

1. **Scripts herdados do Kdenlive** (presentes em `data/scripts/`, rodando
   hoje como processos externos chamados pelo editor): transcrição
   Whisper/Vosk, máscara automática SAM, OTIO, checagem de pacotes/GPU,
   previews de transição. Catálogo em [catalog.md](catalog.md).
2. **Biblioteca de scripts da Fase 18** (MCPLive 2.0): scripts configuráveis
   e documentados dentro do editor, chamáveis na UI e via MCP, mais scripts
   do usuário com manifest e permissões declaradas. Registrados em
   [`additions.md`](../../additions.md) (`auto-captions`, `split-scenes`,
   `track-object`, infraestrutura `userscripts`), **mas ainda não presentes
   nesta árvore nem expostos como tools MCP** — ver o aviso de integração
   abaixo. Contrato para quem for escrevê-los/integrá-los:
   [authoring.md](authoring.md).

## ⚠️ Estado de integração (30/12/2026)

`data/scripts/CMakeLists.txt` já referencia `auto-captions/`,
`split-scenes/`, `track-object/` e `userscripts/` via `add_subdirectory`,
mas esses diretórios não existem nesta cópia — ou seja, **configurar o CMake
a partir desta árvore quebra** até os patches da Fase 18 serem integrados
(ou as linhas serem removidas). Isso é pendência de integração das fases,
não desta documentação; fica registrado aqui para ninguém diagnosticar do
zero. Ao integrar, atualizar esta seção no mesmo commit.

## Princípios (valem para as duas famílias)

- **Degradar honestamente**: sem backend/modelo instalado, o script reporta
  bloqueio (plano `blocked`, código de saída próprio) — nunca inventa saída
  (nenhum `.srt` fabricado, nenhum keyframe chutado).
- **Não tocar o formato**: script produz arquivo padrão (`.srt`, JSON,
  mídia) ou edita via API com undo; projeto continua abrindo no Kdenlive
  upstream. Toda adição nova entra em `additions.md`.
- **Parâmetro tem um nome só**: CLI, `manifest.json`, UI e futura tool MCP
  usam os mesmos nomes e padrões — é isso que permite expor o script via MCP
  sem reescrever a interface dele.
- **Permissão declarada não é sandbox**: Python roda com os privilégios do
  usuário. O modelo é consentimento informado (ver
  [authoring.md](authoring.md)), não isolamento.
