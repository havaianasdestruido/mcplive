<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Pilha de MRs upstream — ordem, gates e plano B

Base: Fase 7 (`dev-docs/mcp/upstream-proposal.md` §2/§4). Aqui só o delta
2.0: gates explícitos por fatia e o que acontece se cada uma for recusada.

## Ordem (não pular)

| # | Fatia | Gate de entrada | Se recusar |
|---|---|---|---|
| 0 | Discussão pública (`discussion-draft.md`) | MRs 1–2 prontos para mostrar; readiness §A verde | seguir fork; MRs 1–4 ainda valem como documentação |
| 1 | Save headless sem diálogo | teste round-trip preservando dados de widget | manter no fork; rebase segue barato (toque enumerável) |
| 2 | IDs estáveis (nome neutro) | auditoria de carry (`pass_list`) fechada e testada | manter `kdenlive:mcp_id`; compatibilidade já provada |
| 3 | Render CLI validado | discussão de desenho aprovada antes do código | manter tool MCP; CLI vira doc do fork |
| 4 | OTIO headless sem `friend` | acessores públicos mínimos aceitos em revisão | manter OTIO próprio em `src/mcp/` |
| 5a | MCP: stdio + leitura, `BUILD_MCP` off | conformance verde nas 2 eras; fuzzing rodando | fork continua sendo o produto; nada se perde |
| 5b | MCP: edição transacional | 5a mergeado; testes undo por tool | idem |
| 5c | GUI ao vivo / multiagente (Fase 19) | 5b mergeado; revisão de segurança da superfície GUI | modo agêntico fica exclusivo da 2.0 |
| 6 | Scripts Python embutidos (Fase 18) | discussão própria; modelo de permissão revisado | biblioteca de scripts fica no fork |
| — | Presets de exportação genéricos (Fase 13) | nenhum (dado) | catálogo do fork; sem custo |

## Gate comum a toda fatia

- [ ] Testes no padrão upstream (ctest), incluindo desfazer/refazer se muta.
- [ ] SPDX/REUSE limpos; string de UI nova passa por i18n ou é marcada
      não-traduzível com justificativa no MR.
- [ ] Descrição explica o problema genérico primeiro; "agente de IA" só
      onde o problema é dele (fatia 5+).
- [ ] Diff pequeno o bastante para revisar numa sentada; se não couber,
      fatiar de novo em vez de pedir revisão heroica.
- [ ] Dono declarado: quem responde bug da fatia depois do merge (nós,
      enquanto o fork existir — dizer isso por escrito no MR).
- [ ] Nenhuma dependência nova sem discussão prévia; licença compatível KDE.

## O que nunca entra na pilha

Branding/binário MCPLive, site/launch/marketplace, catálogo de modelos com
hosting nosso, stock de terceiro, telemetria, prompts opinativos, defaults
agressivos do fork. Não é timidez: cada um desses transforma "fatia
revisável" em "decisão de produto que o upstream não pediu".

## Cadência

Um MR aberto por vez nas fatias 1–4 (revisor upstream é recurso escasso e
voluntário). Rebase do fork sobre upstream a cada release upstream, com ou
sem MR andando — divergência é o risco que mata fork, não recusa.
