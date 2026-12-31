<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Receitas de agente (exemplos prontos)

Cada receita: pedido pra colar, tools que o agente deve usar e como
conferir. Tools citadas existem na referência atual; onde a 2.0 promete
algo a mais (stock/modelos, Fases 15/17), está marcado como futuro.

## 1. Rough cut a partir de trechos
Pedido: "Monte um rough cut de ~60 s com os melhores trechos desta pasta,
na ordem da transcrição, e me mostre antes de renderizar."
Tools: `bin_import`, `transcribe`, `workflow` (rough_cut), `preview`/
contact sheet, `qc`. Conferir: duração e gaps no QC, preview dos cortes.

## 2. Tirar silêncios mantendo sincronia
Pedido: "Remova os silêncios longos mantendo A/V em sincronia; primeiro
me mostra o plano."
Tools: `media_analyze` (silence), `workflow` (remove_silences, dry-run),
`undo` se precisar voltar. Conferir: total removido e preview nas junções.

## 3. Legendar e estilizar
Pedido: "Transcreva, gere legendas em pt-BR com estilo grande e contorno,
e exporte o .srt junto."
Tools: `transcribe`, `subtitles` (from_transcription/style/export), `qc`
(check subtitles). Conferir: cues fora da safe-area e leitura no preview.

## 4. Reframe vertical sem cortar rosto/título
Pedido: "Faça uma versão 9:16 desta sequência sem cortar rosto nem
título; se não der num trecho, me avisa em vez de cortar."
Tools: `sequences` (create), `effect_edit` (set_transform), `preview`,
`qc` (title_safe_area). Conferir: preview quadro a quadro dos trechos
apertados. (Acompanhamento automático de rosto: futuro, Fase 15.)

## 5. Exportar pra plataforma e validar
Pedido: "Exporte pro YouTube e pra Reels, confira os arquivos e me diz
duração/resolução de cada um."
Tools: `render` (presets/start/status), `jobs`, `render_validate`,
`audio` (loudness_adjust). Conferir: validação pós-render, não só o job
"done". Presets por plataforma: fatia a10.
