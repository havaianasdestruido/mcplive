<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Catálogo de modelos de IA — MCPLive 2.0 (Fases 14–15, fatia a05 da Fase 20)

Estado honesto nesta árvore (30/12/2026): **não existe um catálogo único de
modelos no código**. O que existe são fluxos herdados do Kdenlive, cada um com
seu próprio download/instalação (ver `catalog.md`), mais a tool MCP
`transcribe` (`src/mcp/tools/transcribe_tools.cpp`), que usa o backend já
configurado e erra honestamente quando nenhum está instalado. Esta pasta é o
**contrato** para a 2.0 unificar isso — não é uma funcionalidade entregue, e
nenhum arquivo daqui é lido pelo editor hoje.

## Documentos

- [`catalog.md`](catalog.md) — o que já existe nesta árvore, candidatos da
  Fase 15 e os critérios para um modelo entrar no catálogo.
- [`download-contract.md`](download-contract.md) — como download, integridade,
  dependências Python, jobs e exposição via MCP devem se comportar (Fase 14).
- [`catalog.example.json`](catalog.example.json) — exemplo **ilustrativo** do
  formato de entrada do catálogo. URLs e hashes são placeholders marcados
  como `TODO`; nada aqui pode ser baixado a partir deste arquivo.

## Princípios (do PLAN.md, Fases 14–15 e 20)

1. **Local primeiro.** Modelo roda na máquina do usuário; nuvem só com
   opt-in explícito e custo avisado antes de qualquer envio.
2. **Download que funciona ou ensina.** Progresso honesto, retomada após
   falha, verificação de integridade e erro que diz o próximo passo — o
   aceite da Fase 14 é baixar do zero no Windows sem gambiarra manual.
3. **Tudo via MCP também.** Listar, baixar, rodar como job com
   progresso/cancelamento e aplicar o resultado com undo — os mesmos nomes e
   parâmetros da GUI.
4. **Licença e tamanho na cara.** Nenhuma entrada entra no catálogo sem
   licença dos pesos, tamanho de download, hardware mínimo e origem
   verificados. Campo desconhecido fica `null`/`TODO`, nunca inventado.
5. **Degradação honesta.** Sem modelo instalado, a operação falha com
   instrução de instalação; nunca produz resultado fingido.

## Relação com as outras frentes

- Marketplace de modelos/scripts da comunidade: fatia a06
  (`dev-docs/marketplace/`) — o catálogo daqui é a lista curada/embutida; o
  marketplace é a distribuição de terceiros sobre o mesmo formato de entrada.
- Scripts Python que consomem modelos: fatia a04 (`dev-docs/scripts/`).
- Se a Fase 15 já produziu um catálogo em patch isolado, a integração deve
  escolher **uma** fonte de verdade e fazer este documento apontar para ela,
  em vez de manter duas listas que divergem.
