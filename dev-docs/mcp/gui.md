<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCP ao vivo na GUI (Fase 3)

Como um agente MCP edita o projeto **na janela aberta** do mcplive, com o
humano vendo a timeline mexer e podendo desfazer com Ctrl+Z. Para o modo
headless (`--mcp`, `--mcp-http`), ver `build.md` e o `PLAN.md`.

## Desligado por padrão

O servidor MCP dentro da GUI é **opt-in**: vem desligado, e desligado
significa **sem listener nenhum** — nenhum socket, nenhum arquivo de
discovery, nenhuma porta. Ligar é uma ação explícita do usuário:

- Configurações → MCP → "Permitir controle via MCP" (setting KConfig
  `mcpEnabled`, default `false`), ou a ação de menu equivalente
  ligar/desligar.
- Na mesma tela, o modo de permissão (`mcpPermissionMode`):
  `read-only`, `edit` (default) ou `full`. A variável de ambiente
  `MCPLIVE_MCP_PERMISSIONS` tem precedência sobre a setting quando o
  processo é lançado com ela.
- Com o servidor ligado, a janela mostra um indicador de cliente
  conectado, com ação de desconectar. Desligar o MCP derruba os
  clientes, fecha o socket e apaga o arquivo de discovery.

## Como o cliente conecta: bridge stdio

Clientes MCP falam stdio ou HTTP; a GUI escuta num **socket local**
(`QLocalServer`, acesso restrito ao usuário). A ponte é o próprio
binário:

```sh
kdenlive --mcp-bridge
```

O bridge lê o arquivo de discovery, conecta no socket da instância
aberta, autentica e repassa NDJSON stdio↔socket byte a byte (sem
parse, exceto o handshake de auth). É esse comando que vai na
configuração do cliente MCP, por exemplo:

```json
{
  "mcpServers": {
    "mcplive": { "command": "kdenlive", "args": ["--mcp-bridge"] }
  }
}
```

Se não houver GUI com MCP ligado (sem arquivo de discovery, ou socket
morto), o bridge **não abre a GUI**: imprime o erro em stderr e sai com
código != 0. EOF no stdin encerra o bridge; se a GUI fechar o socket,
o bridge sai com erro e mensagem. Stdout do bridge é só protocolo.

## Discovery + autenticação

Ao ligar, a GUI escreve `$XDG_RUNTIME_DIR/mcplive-mcp.json` (fallback:
`QStandardPaths::RuntimeLocation`), permissão **0600**:

```json
{"socket": "<nome QLocalServer>", "token": "<hex>", "pid": 1234, "version": 1}
```

O token é gerado por sessão da GUI e nunca vai para log. O handshake no
socket é a primeira linha NDJSON:

```
→ {"mcplive_auth": "<token>"}
← {"mcplive_auth": "ok"}
```

Token errado, ou cliente que não autentica em 5s, é desconectado sem
nenhuma mensagem MCP ser entregue. Depois do handshake, é o mesmo
NDJSON do transporte stdio (limite de linha 16 MiB, JSON inválido
responde `-32700`). Quem pode ler o arquivo de discovery já é o mesmo
usuário do sistema; o token protege contra outro processo local que
adivinhe o nome do socket sem ler o arquivo.

## Segurança em camadas

1. **Opt-in**: desligado = sem listener (ver acima).
2. **Socket local do usuário** (`QLocalServer` com `UserAccessOption`),
   nada de rede: o modo GUI não abre porta TCP.
3. **Token de sessão** no discovery 0600 + handshake com timeout.
4. **Permissões** da Fase 2 valem igual: `read-only`/`edit`/`full`,
   allowed-roots, auditoria de toda mutação.
5. **Confirmação destrutiva**: se o cliente suporta elicitation, a
   confirmação vira pergunta ao humano (`elicitation/create` no legacy,
   MRTR `input_required` no modern); sem suporte, cai no
   `confirm_token` da Fase 2.
6. **Indicador + desconectar** na janela: o humano sempre sabe que há
   um agente conectado e pode cortar na hora.

## Corrida humano × agente

Humano e agente editam o mesmo documento, com a **mesma pilha de undo**:
cada mutação do agente é um passo nomeado, e Ctrl+Z do humano desfaz.
Para não atropelar:

- Toda mutação aceita `expected_revision`; se a revisão mudou desde a
  leitura (humano editou, outro cliente editou), a chamada falha com
  `revision_conflict` e o agente deve reler antes de repetir.
- `app_status` reporta `mode` (`"gui"` ou `"headless"`), `clients`
  conectados e a `revision` atual.
- Clientes inscritos (`resources/subscribe` no legacy,
  `subscriptions/listen` no modern) recebem
  `notifications/resources/updated` quando a revisão muda, venha a
  mudança do humano ou de outro agente.
- Chamadas de vários clientes são serializadas na thread principal;
  não há edição simultânea de verdade, só intercalada com revisão.

## Testes

- Golden 31–36 em `tests/mcp/golden/` (app_status, subscriptions
  legacy/modern, elicitation fallback/accept, corrida de revisão),
  rodando contra o mock e contra o binário headless.
- `tests/mcptest.cpp`: discovery (round-trip, 0600, token),
  `LocalSocketTransport` (auth certa/errada, NDJSON), dispatch de
  subscribe — guardados por `__has_include`.
- Aceite manual da fase: ligar o MCP na GUI, conectar um cliente via
  `--mcp-bridge`, mandar o agente editar, desfazer com Ctrl+Z,
  provocar `revision_conflict` editando na mão no meio, desligar e
  conferir que o bridge passa a falhar (sem listener).
