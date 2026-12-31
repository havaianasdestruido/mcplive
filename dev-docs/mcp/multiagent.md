<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Colaboração multiagente (Fase 20 — desenho, não implementado)

Estado honesto: hoje um cliente MCP por vez edita (GUI ao vivo, Fase 3;
headless, Fases 0–2), com undo global e `expected_revision`. Este documento
especifica a extensão 2.0 — vários agentes + humano na mesma janela — sem
fingir que ela existe. Nada aqui muda o protocolo atual.

## Modelo

- **Autor**: cada sessão (humano ou cliente MCP) ganha `author_id` estável
  na sessão, nome exibível e cor própria (paleta fixa acessível, nunca só
  cor: ícone/inicial junto). O cursor do agente na timeline (Fase 19) usa
  essa identidade; presença é efêmera e **não** entra no arquivo do projeto.
- **Posse (claim)**: agente declara intenção sobre escopo — sequência,
  track(s) ou faixa de frames — antes de mutar em lote. Claim é aviso
  cooperativo com TTL (ex. 120 s, renovável), não lock duro: o humano
  sempre pode editar; outro agente recebe `claim_conflict` com dono,
  escopo e expiração, e pode esperar, escolher outro escopo ou pedir
  confirmação ao humano. Leitura nunca é bloqueada.
- **Revisão por autor**: toda mutação já carrega revisão do projeto;
  a 2.0 acrescenta `author_id` + rótulo ao passo de undo. Undo continua
  global (Ctrl+Z desfaz o último passo, de quem for) — undo seletivo por
  autor só é oferecido quando os passos posteriores não tocam os mesmos
  objetos; senão a UI explica e oferece snapshot/restaurar em vez de
  desfazer pela metade. Revisão/aceite: passos de agente podem nascer
  `proposed` (visíveis, coloridos) e o humano aceita/rejeita em lote;
  rejeitar = undo daqueles passos na ordem inversa, com o mesmo cuidado.
- **Conflito real**: `expected_revision` continua a guarda. Se a revisão
  mudou desde a leitura, a mutação falha com `stale_revision` e o diff
  resumido (quem, onde) — nunca aplica por cima em silêncio. Operações
  compostas seguem atômicas por tool, como hoje.
- **Segurança**: claim/presença não concedem permissão. Valem os modos
  atuais (`read-only`/`edit`/`full`, roots, confirmações); um agente não
  pode se passar por outro (`author_id` é emitido pelo servidor, não
  declarado pelo cliente) nem derrubar claim alheio — só o humano ou o
  TTL. Desligar o MCP derruba todas as sessões e claims.

## Superfície proposta (aditiva)

Tools novas, sem quebrar as 43 atuais: `presence` (`list`, `announce`
com cursor/seleção), `claims` (`claim`, `release`, `list`) e campos
opcionais `author_id`/`claim_id` nas respostas de mutação e no `undo`
(`list` passa a mostrar autor). Notificações de presença/claim para
clientes que as suportam; polling para os demais. Schema dos objetos em
`multiagent-presence.schema.json`; cenário completo em
`multiagent-scenario.example.json`.

## Aceite (quando implementar)

Dois agentes em tracks diferentes + humano editando: cursores e cores
distintos visíveis, nenhum atropelo silencioso, conflito devolve erro
estruturado, undo por autor respeita dependências, projeto salvo abre no
Kdenlive upstream (presença/claim não vazam pro arquivo) e desligar o MCP
encerra tudo. Testes: claim expirado, claim do humano, undo seletivo
bloqueado por dependência, `stale_revision` com dois escritores.
