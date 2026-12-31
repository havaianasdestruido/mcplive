<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Primeiros passos

Meta: em ~5 minutos depois de compilar, um agente monta um corte simples,
mostra um frame e renderiza — sem você tocar na timeline.

## 1. Obter o MCPLive

Até a 2.0 publicar binários, é compilar (Qt ≥ 6.10, KDE Frameworks ≥ 6.21,
MLT ≥ 7.42, FFmpeg, OpenTimelineIO). Se a sua distro é mais antiga, leia
[`dev-docs/mcp/build.md`](../../dev-docs/mcp/build.md) antes — ele diz onde
os pacotes ficam aquém.

```sh
cmake -B build -G Ninja -DBUILD_MCP=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix "$HOME/.local"   # ou rode de build/bin
```

Teste rápido (silêncio no terminal é o correto: ele fala JSON-RPC no stdio):

```sh
kdenlive --mcp </dev/null; echo "exit=$?"
```

## 2. Escolher o modo

| Modo | Como | Para quê |
|---|---|---|
| GUI ao vivo (recomendado p/ começar) | Abrir o editor, Configurações → MCP → permitir controle; cliente roda `kdenlive --mcp-bridge` | Você vê a timeline mexer e desfaz com Ctrl+Z |
| Headless | `kdenlive --mcp [projeto.kdenlive]` | Lote, automação, agente sozinho |
| HTTP | `kdenlive --mcp-http=8765` (loopback, com token) | Cliente que só fala HTTP |

Na GUI o MCP nasce **desligado**: sem ligar, não existe listener nenhum.

## 3. Conectar o cliente MCP

Config genérica (a maioria dos clientes usa este formato; locais e manias
por cliente em [`dev-docs/mcp/clients.md`](../../dev-docs/mcp/clients.md)):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "kdenlive",
      "args": ["--mcp-bridge"],
      "env": { "MCPLIVE_MCP_ROOTS": "/home/voce/videos" }
    }
  }
}
```

`MCPLIVE_MCP_ROOTS` limita as pastas que o agente pode ler/escrever — ponha
só a pasta do projeto/mídia, não a home inteira. Para headless, troque
`--mcp-bridge` por `--mcp`.

## 4. Primeira edição (fale com o agente)

> Confira o `app_status`, crie um projeto novo, importe `a.mp4` e `b.mp4`
> da minha pasta de vídeos, monte um rough cut com os primeiros segundos de
> cada um, me mostre um frame de preview, renderize para `saida.mp4` e
> valide o arquivo.

O que esperar de volta: IDs estáveis dos clipes, um passo de undo nomeado
por mutação, uma imagem real no preview e, no render, um `job:…` que só
fecha como concluído depois da validação com ffprobe. Ações destrutivas
(sobrescrever, apagar) pedem confirmação antes.

Próximo: [Editando com o agente](editing-with-agent.md).
