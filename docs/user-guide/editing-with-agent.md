<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Editando com o agente

## O ciclo que funciona

1. **Peça com critério verificável.** "Corte os silêncios acima de 0,5s
   mantendo sincronia A/V e me mostre o QC" rende mais que "deixa o vídeo
   bom". Diga formato de saída, duração alvo e o que não pode mudar.
2. **Exija ver antes de aceitar.** O agente tem `preview_frame` (imagem real
   do frame), contact sheet, waveform e relatório de QC — peça o preview nos
   pontos de corte e antes do render. Se ele não olhou, não terminou.
3. **Use `dry_run` no que é grande.** Mutações aceitam plano sem aplicar:
   confira a lista de operações antes de autorizar uma reorganização inteira
   da timeline.
4. **Desfaça sem cerimônia.** Cada mutação do agente é um passo nomeado na
   mesma pilha de undo da GUI. Ctrl+Z desfaz; pedir "desfaz o último passo e
   faz X em vez disso" também.
5. **Render é job, não promessa.** O render roda assíncrono com progresso e
   só conta como pronto após validação (ffprobe). Arquivo "renderizado" que
   não valida é erro reportado, não sucesso.

## Vocabulário que ajuda o agente a acertar

- Tempo é **frame inteiro** na fps do projeto — "frame 240" é exato,
  "mais ou menos 8 segundos" vira chute.
- Clipes/tracks têm **IDs estáveis** (`clip:…`, `track:…`): quando o agente
  citar um ID, você pode pedir operações sobre ele sem ambiguidade de nome.
- Se você editar na mão no meio de uma operação do agente, a próxima chamada
  dele pode falhar com `revision_conflict` — isso é proteção, não bug: ele
  relê o estado e tenta de novo. Ver
  [Problemas comuns](troubleshooting.md).

## O que delegar / o que segurar

Delega bem: rough cut a partir de trechos, remoção de silêncios, legendas e
estilo, reframe vertical, QC antes do export, variantes de corte para você
comparar, render em fila.

Segure para você: decisão editorial final (o agente propõe, você dispõe),
qualquer coisa fora das pastas permitidas, publicação/upload (o MCPLive não
tem tool de publicar — de propósito) e aprovação de ação destrutiva sem ler
o que ela apaga.

## Ainda não é 2.0

Cursor do agente visível na janela, vários agentes em tracks diferentes com
cores próprias, baixar modelo de legenda e clipe stock sem sair do editor e
presets de exportação por plataforma são o escopo da 2.0 (Fases 11–19). Hoje
o agente trabalha pelas tools e você acompanha pela timeline e pelos
previews — sem fingir que o resto já chegou.
