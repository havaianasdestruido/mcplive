<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Site do MCPLive (landing)

Página estática única (`index.html` + `style.css`), sem build, sem
dependência externa (sem CDN, fonte ou analytics de terceiro) — decisão
deliberada para a 2.0: o site não pode quebrar nem rastrear quem só quer
baixar o editor, e qualquer pessoa consegue auditar o que ele carrega
(dois arquivos).

## Publicar

Qualquer hospedagem estática serve. No GitHub Pages: Settings → Pages →
Source "Deploy from a branch", pasta `/site` (ou publicar a pasta num
branch `gh-pages`). Pré-visualizar local:

```sh
python3 -m http.server -d site 8000   # http://localhost:8000
```

## Regras de conteúdo (não quebrar no lançamento)

- **Nada de link de download inventado.** O CTA aponta para o repositório
  até existirem binários assinados da 2.0 (Fases 11–12); aí troca-se pelo
  link real da release, com checksum publicado ao lado.
- **Estado honesto na página**: o que é núcleo entregue (Fases 0–7) e o que
  é promessa da 2.0 ficam separados, como está hoje no bloco "Estado
  honesto". Atualizar esse bloco a cada release, não só no lançamento.
- Números (tools, versões de protocolo, modos) vêm do `README.md` raiz e de
  `dev-docs/mcp/tools-reference.md` — conferir os dois antes de publicar;
  se divergirem, o `tools/list` do servidor rodando é a verdade.
- Sem afiliação implícita com KDE/Kdenlive: o rodapé já diz que é fork
  comunitário. Logo/identidade própria entram com a Fase 11 (hue +20°);
  até lá, nenhum asset do upstream é reutilizado aqui.
- Acessibilidade mínima: HTML semântico, foco visível, contraste do botão
  principal, `prefers-reduced-motion`, funciona sem JavaScript (não há JS).
