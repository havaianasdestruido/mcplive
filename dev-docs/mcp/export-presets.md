<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Presets de exportação por plataforma (Fase 20)

Estado honesto: o render MCP atual (Fase 6) já lista presets do catálogo
(`render` ação `presets`, `render_presets` list/get), renderiza async com
snapshot imutável e valida a saída (`render_validate`). O que falta pra 2.0
é o catálogo **por plataforma** com paridade GUI×MCP — este documento +
`data/export-presets/platform-presets.json` são essa proposta de dados.

## Catálogo proposto

YouTube 1080p/4K, vertical 9:16 (Shorts/Reels/TikTok), quadrado 1:1,
retrato 4:5, X 1080p, master ProRes e áudio MP3 de podcast. Cada preset
traz resolução-alvo, container, `params` dentro da whitelist existente do
render (sem `target=` nem redireção de saída), loudness alvo (LUFS, para
`audio` `loudness_adjust`) e nota de safe-area da UI da plataforma.

Regras que a integração deve respeitar:

- **Reframe não é crop cego**: preset vertical sobre projeto horizontal
  exige decisão explícita (crop com acompanhamento, fundo desfocado ou
  sequência vertical própria) — o preset declara o alvo, não inventa o
  enquadramento. QC (`qc` checks) roda antes do render.
- **FPS do projeto** por padrão; preset não muda cadência sem avisar.
- **Paridade**: mesmo id/nome na GUI e no MCP; agente e humano escolhem
  da mesma lista, e `render_presets get` devolve os params saneados.
- **Fila**: vários presets = vários jobs no registry existente
  (`jobs` list/status/cancel), cada um com snapshot próprio; render
  distribuído fica fora desta fatia.
- Limites de plataforma mudam: os valores são alvo de entrega conferido
  na data do catálogo, não garantia de aceitação — revisar a cada release.

## Validação dos dados

`python3 data/export-presets/validate_platform_presets.py` confere ids
únicos, dimensões pares (exigência do H.264), containers conhecidos e
ausência de chaves proibidas nos params. Sem build, sem rede.
