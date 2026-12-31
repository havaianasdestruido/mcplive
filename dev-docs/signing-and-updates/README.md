<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Assinatura e atualização automática — MCPLive 2.0 (fatia a08 da Fase 20)

Estado honesto nesta árvore (30/12/2026): **nada é assinado e não há
atualização automática**. Não há chave, certificado, manifesto de update nem
código de verificação no fork; as receitas de `packaging/` nem foram
construídas de ponta a ponta e só Linux foi testado (Fase 12). A Fase 20 pede
"releases assinados para Linux/Windows/macOS com atualização automática" —
esta pasta é o desenho e os pré-requisitos, não a entrega.

## Documentos

- [`signing-matrix.md`](signing-matrix.md) — o que assinar em cada
  plataforma/canal, custódia de chaves e o que publicar para verificação.
- [`auto-update.md`](auto-update.md) — como atualizar por canal sem brigar
  com o gerenciador de pacotes, com rollback e consentimento.
- [`update-manifest.example.json`](update-manifest.example.json) — exemplo
  ilustrativo do manifesto; URLs/hashes são placeholders.

## Princípios

1. **Assinatura é do artefato que o usuário baixa**, verificada do jeito que
   a plataforma dele verifica (Gatekeeper, SmartScreen, gerenciador de
   pacotes) — não um selo no site.
2. **Chave fora do repositório e fora de máquina pessoal solta.** Segredo de
   assinatura vive em cofre/CI com acesso mínimo e registro de uso; quem tem
   a chave está nomeado, e perder/comprometer a chave tem plano escrito
   antes de acontecer.
3. **Update nunca é surpresa.** Verificar pode ser automático (opt-in);
   baixar e instalar pedem consentimento, nunca durante edição/render, e
   nunca trocam a versão no meio de um projeto aberto sem avisar.
4. **Canal manda.** Instalação via Flatpak/Snap/loja atualiza pelo canal
   dela; o app não baixa binário por fora para "ajudar". Auto-update próprio
   só onde não há gerenciador (AppImage, instalador Windows, `.dmg`).
5. **Falha de verificação = não instala.** Assinatura/hash divergente aborta
   com erro claro e mantém a versão atual funcionando. Sem "instalar mesmo
   assim" escondido atrás de clique repetido.

## Pré-requisitos que não são código

Certificado de assinatura Windows e conta Apple Developer (custo e
identidade de quem assina são decisão do dono do fork), decisão sobre quem
detém as chaves, e builds reais de Windows/macOS (Fase 12) — assinar
artefato que nunca rodou na plataforma não prova nada. Processo de release
que consome isto: fatia a07 (`dev-docs/release/`).
