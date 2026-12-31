<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Segurança e permissões

Resumo para usuário; o modelo completo está em
[`dev-docs/mcp/security.md`](../../dev-docs/mcp/security.md) e
[`dev-docs/mcp/gui.md`](../../dev-docs/mcp/gui.md).

## As garantias, em linguagem simples

- **Desligado por padrão.** Na GUI, sem você ligar em Configurações → MCP,
  não há servidor, socket nem porta. Desligar derruba os clientes na hora, e
  a janela mostra quando há um agente conectado, com botão de desconectar.
- **Sem comando arbitrário.** Não existe tool de "rodar qualquer comando".
  O agente só faz o que as tools tipadas permitem, dentro do projeto.
- **Pastas limitadas.** `MCPLIVE_MCP_ROOTS` (ou as variantes separadas de
  leitura/escrita) delimita onde ele pode ler e gravar. Fora dali, recusa.
- **Destrutivo pede confirmação.** Sobrescrever/apagar exige confirmação
  (pergunta na interface, se o cliente suportar elicitation; senão um
  `confirm_token` de uso único que você aprova repetindo a chamada).
- **Tudo auditado e desfazível.** Mutações entram no log de auditoria e na
  pilha de undo compartilhada com a GUI.
- **Rede, só loopback.** O modo HTTP escuta em `127.0.0.1`, exige token
  (`MCPLIVE_MCP_TOKEN`) e valida Origin/Host. O modo GUI usa socket local
  do seu usuário, sem porta TCP.

## Modos de permissão

| Modo | O agente pode |
|---|---|
| `read-only` | Inspecionar projeto/timeline/mídia, preview, QC. Não muta nada. |
| `edit` (padrão ao ligar) | Editar dentro das pastas permitidas, com confirmação no destrutivo. |
| `full` | O teto do que as tools oferecem — use só quando souber por quê. |

Comece em `read-only` com um cliente novo: peça um relatório do projeto,
veja se ele entendeu, e só então suba para `edit`.

## Hábitos que valem mais que qualquer setting

1. Roots estreitas: pasta do projeto, não a home.
2. Projeto importante = cópia/commit antes de sessão longa de agente; undo
   protege de edição, não de você fechar sem salvar.
3. Leu a confirmação destrutiva antes de aprovar? É ali que mora o estrago
   possível.
4. Terminou? Desligue o MCP na GUI. Listener que não existe não é atacado.
5. Token HTTP não vai para log, print nem repositório.
