<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Plano de aceite E2E — MCPLive 2.0

## Critérios de entrada (sem isso, não começa)

- Build candidata a release, assinada, nas três plataformas (Fases 11–12),
  com checksums publicados no rascunho da release.
- Kdenlive upstream da versão-base instalado na mesma máquina (o aceite é
  "lado a lado", não "no lugar de").
- Cliente MCP real da matriz da release, conta/modelo/stock de teste com
  licença clara, mídia de teste redistribuível (nada de arquivo pessoal).
- Executor que não implementou a fatia; observador anotando atrito.

## Cenários (ids em `matrix.json`)

- **A1 Instalar lado a lado** — baixar, instalar, abrir; Kdenlive normal
  continua abrindo; desinstalar não toca projetos nem o upstream.
- **A2 Primeiro uso sem terminal** — ligar MCP nas configurações,
  conectar o cliente seguindo só a doc da tela/quickstart.
- **A3 Agente monta vídeo ao vivo** — rough cut pedido em linguagem
  natural; cursor do agente visível; humano intervém no meio; undo
  desfaz passo do agente sem desfazer o do humano.
- **A4 Multiagente** — dois agentes em tracks diferentes, cores próprias,
  sem atropelo; conflito vira erro ensinando a saída, não corrupção.
- **A5 Stock + modelo** — baixar clipe stock (licença visível antes) e
  modelo de legenda dentro do editor; legenda gerada entra na timeline.
- **A6 Exportar** — preset vertical e preset YouTube; saída validada
  (ffprobe) e reproduzível num player comum.
- **A7 Compatibilidade** — o projeto do A3 abre e renderiza no Kdenlive
  upstream; nada some em silêncio.
- **A8 Segurança por padrão** — MCP desligado em instalação limpa;
  fora das pastas permitidas é recusado; destrutivo pede confirmação;
  auditoria registra; telemetria desligada e sem envio.
- **A9 Falha graciosa** — matar o cliente no meio de mutação e de render;
  projeto íntegro, job cancelado/reportado, sem diálogo modal escondido.
- **A10 Atualização** — update assinado aplica e preserva projetos/config;
  update adulterado é recusado.

## Critérios de saída

- Todos os `P0` = `pass` nos três SOs; `P1` falhando exige issue aberta +
  decisão registrada no sign-off (não "depois a gente vê").
- Evidência por caso: versão/commit, SO, cliente MCP, vídeo ou screenshot
  do passo crítico, e o arquivo exportado quando aplicável. Sem evidência
  = não testado.
- Nenhum passo executado exigiu terminal/config manual além do que a doc
  promete; cada atrito vira issue de UX, mesmo com o caso `pass`.

## Severidade

| Nível | Exemplo | Efeito |
|---|---|---|
| S1 | perda/corrupção de projeto, bypass de permissão, update sem assinatura aceito | para a release |
| S2 | fluxo do aceite impossível sem gambiarra num SO | para a release |
| S3 | atrito, mensagem confusa, preset errado | lança só com issue + decisão no sign-off |
| S4 | cosmético | backlog |

## Fora de escopo deste aceite

Performance fina (benchmark da Fase 16), conformance de protocolo (CI),
qualidade editorial do agente (evals do PLAN.md §10). Este plano prova o
produto de ponta a ponta para uma pessoa de verdade — nada além, nada aquém.
