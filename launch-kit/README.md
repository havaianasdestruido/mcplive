<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Launch kit — MCPLive 2.0 (Fase 20)

Material de lançamento **preparado, não publicado**. Nada aqui vai ao ar
antes de: (1) aceite E2E assinado (`dev-docs/acceptance/`), (2) binários
assinados existindo de verdade nas três plataformas (Fases 11–12), e
(3) placeholders `<...>` substituídos por link/número real. Anunciar
download que não existe é a forma mais rápida de perder a confiança que
o resto do kit tenta construir.

## Conteúdo

| Arquivo | Uso |
|---|---|
| `announcement.md` | anúncio longo pt-BR + EN, e versão curta |
| `faq-and-claims.md` | FAQ + lista do que **não** afirmar |
| `assets-and-demo.md` | checklist de assets, roteiro do vídeo-demo, alt text |
| `social.md` | posts curtos por canal, sem link inventado |

## Posicionamento em uma frase

O editor de vídeo feito para humanos e agentes editarem juntos — MCP
nativo dentro do editor (fork do Kdenlive), mesmo arquivo, mesmo undo,
humano sempre podendo assumir.

## Públicos e o que cada um precisa ouvir

- **Editor que usa IA:** "peça o rough cut, veja o agente trabalhar na
  janela, desfaça o que não gostar com Ctrl+Z."
- **Desenvolvedor/agente:** tools tipadas, IDs estáveis, dry-run, preview
  real, conformance dual-era, segurança por padrão (off, roots, auditoria).
- **Comunidade Kdenlive/KDE:** fork respeitoso, arquivo compatível,
  proposta upstream em fatias (`dev-docs/upstream-2.0/`), sem afiliação
  implícita nem "oficial" inventado.

## Ordem de publicação (quando os gates abrirem)

1. Release no GitHub com notas (template da fatia a07) + checksums.
2. Site (`site/`, fatia a01) com link real de download no lugar do TODO.
3. Anúncio longo (blog/README) → posts curtos apontando para ele.
4. Vídeo-demo da 2.0 (roteiro em `assets-and-demo.md`).
5. Discussão upstream é **outro** momento (`dev-docs/upstream-2.0/`) —
   não misturar lançamento com pedido de merge.
