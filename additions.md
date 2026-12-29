<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Additions — o que o fork ganhou além do Kdenlive upstream

Registro pedido pelo Pato em 28/12/2026: tudo que for implementado de novo
no fork **fora da relação MCP** — transição, efeito, composição, título,
gerador, o que for — entra aqui, com a fase/motivo e o estado de
compatibilidade do arquivo `.kdenlive` com o Kdenlive upstream normal
(regra das Fases 8–10: o projeto entregue tem que abrir no upstream;
adição que quebra isso precisa de fallback/degradação documentado aqui).

Formato de cada entrada:

## <nome> (Fase N, data)
- **Tipo:** transição | efeito | composição | título | outro
- **Por quê:** qual vídeo/necessidade pediu
- **Onde:** arquivos/commits
- **Upstream:** abre no Kdenlive normal? degrada como? (efeito desconhecido
  é ignorado? vira placeholder? precisa de bake?)
- **MCP:** exposto em qual tool/catálogo (se aplicável)

---

## (nenhuma ainda — Fases 0–6 são só MCP; a primeira entrada deve vir da Fase 8)
