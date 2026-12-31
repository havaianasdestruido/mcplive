<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Checklist de release

Copiar para a issue/nota da versão e marcar com evidência (link do CI, log,
checksum), não de memória. Item sem evidência = item não feito.

## Congelamento

- [ ] Escopo fechado: lista do que entra; o resto vai para a próxima versão,
      sem exceção de última hora sem reabrir o aceite.
- [ ] Versão do produto e base upstream registradas; tag planejada
      (`vX.Y.Z`) ainda não criada.
- [ ] `additions.md` atualizado com tudo que o fork ganhou fora do MCP e o
      estado de compatibilidade do `.kdenlive` com o upstream.
- [ ] Documentação da versão conferida (usuário, MCP, scripts, modelos) —
      contagem de tools e comandos gerados/conferidos, não copiados de prosa
      antiga.

## Qualidade (antes de gerar artefato)

- [ ] Testes unitários/integração verdes no commit da release.
- [ ] Conformidade MCP oficial rodada; baseline de falhas esperadas só
      encolheu ou foi justificada item a item.
- [ ] Aceite E2E da 2.0 (fatia a16) executado: instalar ao lado do Kdenlive,
      agente monta vídeo na janela, baixa clipe/modelo, exporta — por
      plataforma que for ser publicada.
- [ ] Benchmark da versão gerado (fatia a11) e regressão visual sem quebra
      não explicada.
- [ ] Projeto editado via MCP abre no Kdenlive upstream da mesma base e
      renderiza; vídeo-prova da versão refeito ou explicitamente adiado nas
      notas.

## Artefatos

- [ ] Build limpo a partir da tag, em ambiente registrado (versões de
      Qt/KF/MLT/FFmpeg anotadas nas notas).
- [ ] Smoke test por artefato: abre, `--mcp` responde `initialize` com
      stdout limpo, render curto funciona, `kdenlive_render`/`melt`/
      `ffmpeg` alcançáveis (requisitos de `packaging/linux/README.md`).
- [ ] Assinatura/notarização por plataforma conforme a08; verificação feita
      numa máquina limpa, do jeito que o usuário vai ver (Gatekeeper/
      SmartScreen inclusive).
- [ ] SHA-256 de cada artefato calculado e publicado; segunda pessoa
      reconferiu a partir do arquivo baixado, não do arquivo local.

## Publicação e depois

- [ ] Tag criada no commit exato dos artefatos; notas publicadas a partir do
      template, com limitações conhecidas e plataformas ausentes declaradas.
- [ ] Canal de atualização (a08) apontando para a versão só depois de os
      artefatos estarem baixáveis e verificados.
- [ ] Anúncio (site a01, launch kit a15) só depois de download testado por
      alguém fora da máquina de build.
- [ ] Janela de observação definida: quem acompanha issues nas primeiras
      48 h e qual é o critério para hotfix (versão nova, nunca trocar o
      artefato publicado em silêncio).
