<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Feedback e telemetria — só opt-in (Fase 20)

Estado hoje, sem enfeite: **não existe telemetria no MCPLive.**
`dev-docs/mcp/security.md` afirma isso ("there is no upload or telemetry
anywhere in the MCP code") e continua verdade. Esta pasta é o contrato que
qualquer telemetria futura tem que cumprir *antes* de existir código — e o
canal de feedback que já pode funcionar sem coletar nada.

## Canal de feedback (funciona hoje, coleta zero)

- Bugs e pedidos: templates em `.github/ISSUE_TEMPLATE/` (`bug-report.yml`,
  `feature-feedback.yml`). Eles pedem versão, sistema, modo MCP e passos de
  reprodução — e avisam explicitamente para **não** colar token, caminho
  privado nem mídia do projeto.
- Feedback de uso ("o agente travou aqui", "essa tool confunde") vai no
  template de feature/feedback, com campo próprio para a tool envolvida.
  É qualitativo de propósito: é o que melhora tool design, não contagem.

## Telemetria (não implementada; contrato em `privacy-contract.md`)

Resumo das regras duras — detalhe e justificativa no contrato:

1. **Desligada por padrão, para sempre.** Opt-in explícito, revogável num
   clique, sem dark pattern, sem "ativar para continuar". Quem nunca viu o
   diálogo = desligado.
2. **Allowlist, não denylist.** Só os eventos/campos de `event.schema.json`
   podem sair da máquina. Campo novo = mudança de schema revisada + novo
   consentimento se mudar a natureza do dado.
3. **Nada de conteúdo.** Nunca nome/caminho de projeto ou mídia, texto de
   legenda/título, prompt, argumento de tool, frame, áudio, hostname,
   usuário, IP guardado, ou identificador persistente de pessoa/máquina.
4. **Preview antes de enviar.** Fila local inspecionável: o usuário vê o
   JSON exato que sairia, pode apagar a fila e desligar — apagar é apagar.
5. **Sem SDK de terceiro.** Se um dia houver envio, é HTTPS direto para
   endpoint do projeto, código auditável no repo. Nada de analytics
   embutido de empresa.
6. **MCP não é canal de telemetria.** Nenhuma tool lê, liga ou envia
   telemetria; agente nenhum consente pelo usuário. Consentimento é ato
   humano na GUI (ou flag explícita do dono da máquina no headless).

## Arquivos

| Arquivo | O quê |
|---|---|
| `privacy-contract.md` | regras, eventos permitidos/proibidos, retenção, exclusão, gates de implementação |
| `event.schema.json` | schema fechado (`additionalProperties: false`) do único payload permitido |
| `validate_event.py` | validador stdlib do schema + regras que schema não expressa (sem path/URL/token) |
| `.github/ISSUE_TEMPLATE/*.yml` | canal de feedback que já funciona |

Validação local: `python3 dev-docs/feedback-telemetry/validate_event.py --self-test`
