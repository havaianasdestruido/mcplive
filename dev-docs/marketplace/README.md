<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Marketplace da comunidade — MCPLive 2.0 (fatia a06 da Fase 20)

Estado honesto nesta árvore (30/12/2026): **não existe marketplace do
MCPLive** — nem servidor, nem formato de pacote, nem tela de instalação.
Esta pasta é o desenho para a 2.0 ("marketplace de scripts/modelos da
comunidade, instalar com um clique, permissões declaradas", PLAN.md Fase 20),
não uma funcionalidade entregue.

## O que já existe e não deve ser reinventado

O Kdenlive upstream já distribui conteúdo da comunidade via **KNewStuff**
(`data/knewstuff/*.knsrc`): templates de efeito, esquemas de teclado, LUTs,
perfis de renderização, títulos e wipes, vindos dos providers do KDE
(`autoconfig.kde.org/ocs/providers.xml`). Isso é conteúdo declarativo, sem
código executável. O marketplace do MCPLive cobre o que o KNewStuff não
cobre — **scripts Python (Fase 18) e entradas de modelo de IA (Fases 14–15)**
— e deve conviver com ele, não substituí-lo nem duplicar as categorias dele.

## Documentos

- [`package-format.md`](package-format.md) — formato do pacote, manifest,
  permissões declaradas, compatibilidade e instalação.
- [`trust-and-moderation.md`](trust-and-moderation.md) — revisão, níveis de
  confiança, licenças, remoção e o que "um clique" pode e não pode esconder.
- [`manifest.example.json`](manifest.example.json) — exemplo ilustrativo do
  manifest; nenhum pacote real pode ser instalado a partir dele.

## Princípios

1. **Permissão declarada não é sandbox.** Script Python roda com o acesso do
   processo (ver fatia a04, `dev-docs/scripts/`). O marketplace declara e
   mostra permissões, mas nunca vende isso como isolamento.
2. **Nada executa sozinho.** Instalar não roda código; script de projeto
   nunca sombreia um instalado nem auto-executa ao abrir o projeto.
3. **Um clique depois de ler.** O clique único vale para baixar/instalar; a
   tela anterior mostra autor, licença, tamanho, permissões e o que muda no
   sistema — sem letra miúda.
4. **Modelo de terceiro segue o catálogo.** Entrada de modelo no marketplace
   usa o mesmo formato e as mesmas exigências de hash/licença/hardware da
   fatia a05 (`dev-docs/models/`); o marketplace não é atalho para pular a
   verificação.
5. **Desinstalar é de verdade.** Remover apaga pacote e dependências
   exclusivas, e projeto que usava o script/modelo degrada com aviso, sem
   quebrar o arquivo `.kdenlive` no upstream.
