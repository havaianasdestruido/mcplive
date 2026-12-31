<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# FAQ e afirmações proibidas

## FAQ (respostas curtas e verdadeiras)

**É o Kdenlive oficial?** Não. É um fork independente, sem afiliação com
KDE/Kdenlive. O que for genérico está sendo proposto upstream em fatias
pequenas (`dev-docs/upstream-2.0/`).

**Preciso de terminal ou script externo?** Não para o fluxo principal:
instala, abre, liga o MCP nas configurações e conecta seu cliente. O modo
headless existe para automação/CI, não como obrigação.

**O agente pode apagar meu projeto?** MCP vem desligado; ligado, trabalha
nas pastas que você permitir, ação destrutiva pede confirmação, e tudo é
undo nomeado + auditoria. Detalhe em `dev-docs/mcp/security.md`.

**Meu projeto abre no Kdenlive normal?** Sim — essa é regra do fork,
testada no aceite. Adição que degrada tem fallback documentado em
`additions.md`.

**Coleta telemetria?** Não por padrão e nunca sem opt-in explícito, com
preview do payload. Contrato em `dev-docs/feedback-telemetry/`.

**Quais clientes MCP funcionam?** Os da matriz de clientes testada por
release `<link>` — não prometer cliente não testado.

**Custa quanto?** Software livre (GPL). Modelos/stock de terceiro seguem
a licença e o preço deles, mostrados antes de baixar.

## Não afirmar (mesmo que pareça inofensivo)

- ❌ "Oficial", "parceria com KDE/Kdenlive", logo/nome que sugira isso.
- ❌ Download/plataforma/data que ainda não existe; "em breve" com data
  inventada; screenshot de feature não entregue como se fosse real.
- ❌ Número sem fonte no repo: contagem de tools vem da referência gerada
  (`dev-docs/mcp/tools-reference.md`), benchmark vem da página pública
  (fatia a11), conformance vem do relatório da release.
- ❌ "100% seguro" / "impossível o agente errar": o desenho é permissão,
  confirmação, undo e auditoria — dizer isso, não absoluto.
- ❌ Comparativo depreciativo com outro editor; a proposta se sustenta só.
- ❌ Prometer upstream ("vai entrar no Kdenlive"): propor é nosso,
  aceitar é deles.
