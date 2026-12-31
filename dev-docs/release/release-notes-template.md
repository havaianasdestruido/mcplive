<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Modelo de notas de release

Copiar, preencher tudo e apagar esta instrução. Seção vazia se escreve
"nenhum/nenhuma" — apagar a seção esconde a pergunta que ela faz.

---

# MCPLive X.Y.Z

Data: AAAA-MM-DD · Canal: stable | beta | nightly ·
Base: Kdenlive (versão upstream) · Tag: `vX.Y.Z`

Uma frase honesta sobre o que esta versão é. Se for pré-release ou faltar
plataforma, dizer aqui, não no rodapé.

## Downloads

| Plataforma | Arquivo | SHA-256 |
|---|---|---|
| Linux (AppImage) | `TODO` | `TODO` |
| Linux (Flatpak) | `TODO` | `TODO` |
| Windows | `TODO` | `TODO` |
| macOS | `TODO` | `TODO` |

Plataforma ausente: remover a linha **e** declarar a ausência em
"Limitações conhecidas". Como verificar assinatura/checksum: link para as
instruções da a08.

## Novidades

- O que o usuário ganha, em linguagem de usuário; detalhe técnico linkado.

## Correções

- Bug corrigido + como ele se manifestava.

## Mudanças incompatíveis / migração

- O que quebra, o que o usuário precisa fazer, e o que acontece com projeto
  antigo. "Nenhuma" também é resposta válida — quando for verdade e tiver
  sido testada abrindo projeto da versão anterior e do upstream.

## Limitações conhecidas (obrigatório)

- Plataformas não publicadas ou não testadas, funcionalidades anunciadas no
  plano e ainda ausentes, problemas conhecidos com contorno quando houver.

## Compatibilidade

- Projeto `.kdenlive` desta versão abre no Kdenlive upstream (versão) —
  testado como, com qual projeto.
- Revisões do protocolo MCP suportadas e clientes testados nesta versão.

## Créditos e licenças

- Upstream Kdenlive/KDE, modelos e mídia de terceiros com suas licenças,
  contribuidores da versão.
