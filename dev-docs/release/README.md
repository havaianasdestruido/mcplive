<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Processo de release — MCPLive 2.0 (fatia a07 da Fase 20)

Estado honesto nesta árvore (30/12/2026): **não há release pública do
MCPLive, nem pipeline de release**. Não existe `.github/workflows/` nesta
cópia; as receitas em `packaging/` (Linux AppImage/Flatpak, Windows, macOS)
declaram nos próprios READMEs que nenhuma foi construída de ponta a ponta, e
só Linux foi testado (Fase 12). Este documento é o processo proposto para
quando as Fases 11–12 entregarem o app próprio — não descreve algo rodando.

## Versionamento: dois números, sem confusão

- A base upstream usa o esquema do KDE (`CMakeLists.txt`:
  `RELEASE_SERVICE_VERSION_*`, hoje 27.03.70 nesta árvore, micro ímpar =
  desenvolvimento). Esse número continua existindo internamente e nas notas
  de compatibilidade ("baseado no Kdenlive X").
- A versão do produto MCPLive é própria e semântica (`2.0.0`), mostrada ao
  usuário, na tag (`v2.0.0`) e nos artefatos. Nunca reutilizar número já
  publicado, nem mesmo para corrigir artefato quebrado — corrige-se com
  versão nova e nota explicando.

## Canais

| Canal | Para quem | Regra |
|---|---|---|
| `stable` | usuário final | Só artefato assinado (a08), aceite completo da checklist |
| `beta`/`rc` | quem quer testar o lançamento | Mesmo pipeline do stable, aviso claro de pré-release |
| `nightly`/dev | desenvolvimento | Pode quebrar; nunca apresentado como download recomendado |

Promoção entre canais é ato explícito de quem lança, registrado nas notas —
build verde sozinho não promove nada.

## Artefatos por release (matriz alvo da 2.0)

Linux (AppImage e Flatpak), Windows (instalador) e macOS (`.dmg`), cada um
com checksum SHA-256 publicado junto, notas da versão e — quando a a08
estiver implementada — assinatura verificável por plataforma. Artefato de
plataforma que não passou no aceite daquela plataforma **não entra** na
release "para completar a grade": publica-se sem ela, dizendo isso nas
notas (hoje isso significa: só Linux poderia sequer ser candidato).

## Papéis e regra de ouro

Quem lança (release manager da vez) roda a checklist, assina/publica e
escreve as notas; uma segunda pessoa confere checksums e o aceite antes do
anúncio. Regra de ouro herdada do projeto: **nada é anunciado como pronto
sem ter sido executado** — receita escrita, patch isolado e build de outra
plataforma não contam como prova.

## Documentos

- [`checklist.md`](checklist.md) — passo a passo do congelamento ao anúncio.
- [`release-notes-template.md`](release-notes-template.md) — modelo das
  notas, incluindo a seção de limitações conhecidas (obrigatória).
- Assinatura e atualização automática: fatia a08
  (`dev-docs/signing-and-updates/`). Benchmark público por release: fatia
  a11. Site/landing do lançamento: fatia a01.
