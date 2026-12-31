<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# MCPLive 2.0 — o que muda para quem integra via MCP

Fase 20 do [`PLAN.md`](../../PLAN.md): transformar o fork em produto — "o
editor de vídeo feito pra humanos e agentes editarem juntos". Este documento
é o contrato de compatibilidade da 2.0 para clientes MCP e o estado honesto
de cada frente. Regra da casa: **nada aqui é promessa de data**; frente só
vira "entregue" quando o aceite dela passa, e esta página é atualizada no
mesmo commit.

## O que NÃO muda na 2.0 (compatibilidade)

- **Protocolo**: dual-era continua — modern `2026-07-28`, legacy
  `2025-11-25` (aceita `2025-06-18`/`2025-03-26`). Cliente que funciona hoje
  continua funcionando; nenhuma tool existente muda de nome ou de semântica
  sem entrada explícita de migração neste documento.
- **Formato de projeto**: `.kdenlive` continua abrindo no Kdenlive upstream
  da mesma versão. Adições fora do MCP seguem registradas em
  [`additions.md`](../../additions.md) com degradação documentada.
- **Segurança por padrão**: GUI nasce com MCP desligado; permissões
  `read-only`/`edit`/`full`, roots, confirmação destrutiva, auditoria, HTTP
  só loopback com token, sem escape hatch de comando arbitrário. A 2.0 não
  afrouxa nada disso para "facilitar o onboarding".
- **Invariantes de edição**: mutação = um passo de undo nomeado compartilhado
  com a GUI; `dry_run`, `expected_revision`, rollback transacional, IDs
  estáveis, frames inteiros.

## O que a 2.0 adiciona (por frente, com a fase dona)

| Frente | Fase | Estado nesta cópia |
|---|---|---|
| App próprio `ultimate.quack.mcplive`, logo hue +20°, lado a lado com o Kdenlive | 11 | Planejado; binário ainda é `kdenlive` |
| Releases assinados Linux/Windows/macOS + auto-update | 12 | Planejado; hoje só Linux testado, build do código |
| Exportação com paridade GUI×MCP + presets por plataforma | 13 | Núcleo tipado `export{}` em patch isolado, sem aceite real |
| Catálogo/download de modelos de IA | 14–15 | Auditoria/patches isolados; motor retomável pendente |
| Benchmark público + CI de regressão visual | 16 | Planejado |
| Mídia stock/buscadores direto pro bin, licença clara | 17 | Planejado |
| Scripts Python no editor (UI + MCP, permissões declaradas) | 18 | Scripts registrados em `additions.md`; integração pendente — ver `dev-docs/scripts/` |
| Modo agêntico ao vivo: cursor do agente, multiagente com cores, undo por autor | 19 | Planejado |
| Site, guias, exemplos/templates, feedback/telemetria opt-in | 20 | Site e guias nesta leva; resto em frentes próprias |

Estados acima refletem os relatórios das fases até 30/12/2026; quem integrar
uma frente atualiza a linha dela aqui.

## Decisão a revisitar: nome do binário/app-id

[`branding.md`](branding.md) (Fase 7) recomenda manter binário `kdenlive` e
app-id `org.kde.kdenlive`, revisitando se o fork passar a ter releases
públicas para quem não tem o upstream — exatamente a premissa da 2.0, cujo
plano pede app próprio `ultimate.quack.mcplive` instalável lado a lado. As
duas posições não podem valer ao mesmo tempo no lançamento: a decisão (e o
custo de coexistência/rebase/trademark que `branding.md` detalha) precisa
ser tomada e registrada antes do primeiro binário público, porque trocar
app-id depois quebra instalação lado a lado e diretórios de configuração de
quem já instalou.

## Aceite da 2.0 (do PLAN, sem rebaixar)

Uma pessoa baixa o MCPLive 2.0 em qualquer sistema, instala ao lado do
Kdenlive, pede pro agente montar um vídeo vendo ele trabalhar na janela,
baixa um clipe stock e um modelo de legenda, exporta — sem abrir terminal e
sem gambiarra. Enquanto qualquer passo disso exigir compilar, editar config
na mão ou contornar erro, a 2.0 não lançou — é beta com nome bonito.

## Migração para integradores

1. Nada a fazer para o núcleo atual: mesma config de cliente, mesmos modos
   (`--mcp`, `--mcp-bridge`, `--mcp-http`), mesmas variáveis
   (`MCPLIVE_MCP_ROOTS`, `MCPLIVE_MCP_TOKEN`, `MCPLIVE_MCP_PERMISSIONS`).
2. Quando o app próprio existir, o `command` da config muda de `kdenlive`
   para o binário novo — este documento ganha a tabela exata por sistema
   operacional no commit que introduzir o binário, não antes.
3. Tools novas da 2.0 (export presets, modelos, stock, scripts) entram como
   adições ao catálogo gerado; cliente antigo simplesmente não as vê usar.
