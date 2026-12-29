<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Matriz de clientes MCP

Como conectar cada cliente ao mcplive, qual revisão do protocolo cada um
negocia e o que esperar de elicitation / Tasks / imagem em cada um.

> **Honestidade primeiro:** até a Fase 7, o que foi **testado de verdade**
> contra o binário real é o harness golden (`tests/mcp/`, as duas eras), a
> suíte oficial de conformance nas revisões `2025-11-25` e `2026-07-28`
> (baselines em `tests/mcp/conformance-baseline-*.yml`) e o **MCP
> Inspector** (CLI, legacy: listou tools e chamou `app_status`). Os cinco
> clientes abaixo estão **documentados, não testados** neste repo — as
> configurações seguem o formato público de cada cliente e a revisão
> esperada segue o PLAN.md §2 (D1). Quando um cliente for exercitado de
> verdade, registrar aqui data, versão do cliente e revisão negociada
> (visível no log de auditoria / `app_status`).

## O servidor, em resumo

- **Dual-era:** modern `2026-07-28` (stateless, `server/discover`, MRTR,
  `subscriptions/listen`, extensão Tasks) e legacy `2025-11-25` (aceita
  também `2025-06-18` e `2025-03-26` no `initialize`). O cliente escolhe;
  o servidor responde na era dele.
- **Headless (stdio):** o cliente lança `kdenlive --mcp [projeto.kdenlive]`
  e é dono do documento. Sem janela.
- **Ao vivo na GUI (bridge):** com o MCP ligado em Configurações → MCP
  (opt-in, desligado por padrão), o cliente lança `kdenlive --mcp-bridge`,
  um shim stdio → socket local da instância aberta (ver `gui.md`). Sem GUI
  escutando, o bridge sai com erro claro — não abre GUI escondido.
- **HTTP loopback (opcional):** `--mcp-http <porta>` serve Streamable HTTP
  em `127.0.0.1` e exige bearer token em `MCPLIVE_MCP_TOKEN`. Só faz
  sentido para cliente que não lança processo local; para os cinco abaixo,
  stdio é o caminho.
- **Ambiente útil na config do cliente:** `MCPLIVE_MCP_PERMISSIONS`
  (`read-only`|`edit`|`full`, default `edit` headless),
  `MCPLIVE_MCP_ROOTS` / `MCPLIVE_MCP_READ_ROOTS` /
  `MCPLIVE_MCP_WRITE_ROOTS` (allowed-roots de leitura/escrita),
  `MCPLIVE_MCP_AUDIT_LOG`. Não existem flags `--mcp-root` — raiz é só por
  ambiente (o exemplo antigo do PLAN.md §12 é aspiracional).
- Troque `kdenlive` pelo caminho absoluto do binário do fork se ele não
  estiver no `PATH` do cliente (clientes GUI costumam herdar um `PATH`
  pobre — é a causa nº 1 de "servidor não sobe").

## Resumo

| Cliente | Config | Revisão esperada | Elicitation | Tasks | Imagem (preview) | Testado? |
|---|---|---|---|---|---|---|
| Claude Code | `.mcp.json` / `claude mcp add` | modern `2026-07-28` | MRTR `input_required` | sim (extensão) | sim | não |
| Codex | `~/.codex/config.toml` | legacy `2025-11-25` | `elicitation/create` se anunciado | não (usa `jobs`) | depende do host | não |
| Cursor | `.cursor/mcp.json` | legacy (aparentemente) | se anunciado | não (usa `jobs`) | sim na UI de chat | não |
| VS Code | `.vscode/mcp.json` (`servers`) | legacy `2025-11-25` | se anunciado | não (usa `jobs`) | sim no chat | não |
| Claude Desktop | `claude_desktop_config.json` | legacy `2025-11-25` | se anunciado | não (usa `jobs`) | sim | não |

"Elicitation se anunciado": o servidor só pede confirmação interativa
quando o cliente anuncia a capability; sem ela, ação destrutiva cai no
fluxo `confirm_token` (a tool responde `confirmation_required` e o agente
repete a chamada com o token). Nenhum cliente fica sem caminho.

"Tasks": a extensão `io.modelcontextprotocol/tasks` só existe na era
modern. Cliente legacy acompanha render/transcrição pela tool `jobs`
(list/status/cancel) e `render` status — mesmo job, outra fachada.

"Imagem": `preview_frame`/`contact_sheet` devolvem bloco de conteúdo
`{type:"image"}` de verdade. Cliente que não renderiza imagem no
resultado de tool ainda recebe o `structuredContent` (metadados); o
agente perde o olho, não a tool.

## Claude Code

Headless, no projeto (`.mcp.json` na raiz) ou via CLI
(`claude mcp add mcplive -- kdenlive --mcp`):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "kdenlive",
      "args": ["--mcp"],
      "env": { "MCPLIVE_MCP_WRITE_ROOTS": "/home/usuario/Videos/projetos" }
    }
  }
}
```

Ao vivo na GUI: troque `args` para `["--mcp-bridge"]` (e ligue o MCP na
janela aberta antes). Esperado: negocia **modern**, então confirmação
destrutiva vira MRTR, progresso de render chega como
`notifications/progress` e dá para usar `tasks/*`. Não testado neste repo.

## Codex

`~/.codex/config.toml` (TOML, não JSON):

```toml
[mcp_servers.mcplive]
command = "kdenlive"
args = ["--mcp"]

[mcp_servers.mcplive.env]
MCPLIVE_MCP_WRITE_ROOTS = "/home/usuario/Videos/projetos"
```

Ao vivo: `args = ["--mcp-bridge"]`. Esperado: **legacy**; sem Tasks —
acompanhar job longo via tool `jobs`. Não testado neste repo.

## Cursor

`.cursor/mcp.json` no projeto (ou `~/.cursor/mcp.json` global):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "kdenlive",
      "args": ["--mcp"],
      "env": { "MCPLIVE_MCP_WRITE_ROOTS": "/home/usuario/Videos/projetos" }
    }
  }
}
```

Ao vivo: `args: ["--mcp-bridge"]`. Esperado: **legacy** (o PLAN.md registra
Cursor como aparentemente ainda legacy; se ele passar a falar modern, o
servidor acompanha sem mudança de config). Não testado neste repo.

## VS Code

`.vscode/mcp.json` — atenção: a chave é **`servers`**, não `mcpServers`,
e cada entrada declara `type`:

```json
{
  "servers": {
    "mcplive": {
      "type": "stdio",
      "command": "kdenlive",
      "args": ["--mcp"],
      "env": { "MCPLIVE_MCP_WRITE_ROOTS": "/home/usuario/Videos/projetos" }
    }
  }
}
```

Ao vivo: `args: ["--mcp-bridge"]`. Esperado: **legacy**. O VS Code também
aceita servidor HTTP (`"type": "http"`, `url`) — daria para apontar para
`--mcp-http`, mas stdio é mais simples e não expõe porta. Não testado
neste repo.

## Claude Desktop

`claude_desktop_config.json` (Configurações → Desenvolvedor → Editar
config; reiniciar o app depois de editar):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "/caminho/absoluto/kdenlive",
      "args": ["--mcp"],
      "env": { "MCPLIVE_MCP_WRITE_ROOTS": "/home/usuario/Videos/projetos" }
    }
  }
}
```

Caminho absoluto aqui é quase obrigatório: app GUI não herda o `PATH` do
shell. Ao vivo: `args: ["--mcp-bridge"]`. Esperado: **legacy**. Não
testado neste repo.

## Problemas comuns (todos os clientes)

- **Servidor não sobe / timeout no handshake:** caminho do binário (use
  absoluto), build sem MCP (`BUILD_MCP=OFF` faz `--mcp` sair com erro
  claro em stderr) ou bridge sem GUI com MCP ligado.
- **Tool recusa caminho:** allowed-roots — ajuste
  `MCPLIVE_MCP_WRITE_ROOTS`/`MCPLIVE_MCP_READ_ROOTS` na config ou abra o
  projeto de dentro da raiz permitida. O erro nomeia a raiz que falta.
- **Confirmação destrutiva "trava":** cliente sem elicitation — o fluxo é
  `confirm_token`, o agente precisa repetir a chamada idêntica com o
  token da resposta `confirmation_required`.
- **Render longo sem progresso visível:** cliente legacy não tem Tasks;
  peça status pela tool `jobs`/`render`. Progresso por notificação exige
  o cliente mandar `_meta.progressToken`.
- **Stdout poluído quebra o cliente:** não deveria acontecer (stdout é
  reservado ao protocolo); se acontecer, é bug do fork — guardar o stderr
  do servidor e abrir issue com a revisão negociada.
