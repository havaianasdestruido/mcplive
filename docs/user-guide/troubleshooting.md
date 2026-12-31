<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Problemas comuns

## O cliente não conecta no modo GUI

Confira, nesta ordem: (1) o editor está aberto **e** o MCP ligado em
Configurações → MCP — o bridge (`kdenlive --mcp-bridge`) não abre a GUI por
você; sem GUI com MCP ligado ele imprime o erro em stderr e sai com código
≠ 0; (2) a config do cliente aponta para `--mcp-bridge`, não `--mcp`;
(3) você não desligou o MCP no meio (isso apaga o arquivo de discovery e
derruba clientes de propósito). Detalhe do mecanismo:
[`dev-docs/mcp/gui.md`](../../dev-docs/mcp/gui.md).

## "Arquivo não encontrado" para mídia que existe

Quase sempre é roots: o caminho está fora de `MCPLIVE_MCP_ROOTS` (ou das
variantes read/write). Amplie para a pasta da mídia — não para a home — e
reinicie o cliente para ele reler o ambiente.

## `revision_conflict`

Você (ou outro cliente) editou entre a leitura e a escrita do agente. A
chamada é recusada para ele não editar por cima do seu trabalho. Peça para
ele reler o estado (`app_status`/leitura da timeline) e repetir. Se
acontecer em loop, provavelmente dois agentes estão disputando a mesma
timeline: pause um.

## `stale_id` / o agente editou "o clipe errado"

IDs são estáveis, mas clipe apagado/recriado ganha ID novo; o servidor
recusa ID velho com `stale_id` em vez de chutar. Peça uma listagem fresca da
timeline e opere pelos IDs novos.

## Render "concluiu" mas o arquivo não presta

Não deveria: conclusão exige validação com ffprobe. Se o job reportou erro
de validação, o arquivo pode existir parcial — trate como falho, leia o erro
do job e re-renderize. Render longo: acompanhe pelo status do job, não pelo
tamanho do arquivo crescendo.

## O agente diz que fez, mas a timeline não mudou

Peça o `app_status` (modo, permissão, revisão) e um `preview_frame` do ponto
editado. Causas típicas: cliente conectado em outro projeto/instância,
permissão `read-only`, ou `dry_run` ligado na chamada. A revisão tem que ter
avançado depois de uma mutação de verdade.

## Headless trava / não responde

Stdout do modo `--mcp` é só protocolo; log vai para stderr. Se um cliente
misturar os dois, o handshake quebra. Teste isolado:
`kdenlive --mcp </dev/null; echo "exit=$?"` deve sair limpo. Conformidade e
clientes conhecidos: [`dev-docs/mcp/conformance.md`](../../dev-docs/mcp/conformance.md),
[`dev-docs/mcp/clients.md`](../../dev-docs/mcp/clients.md).
