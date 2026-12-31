<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Proposta upstream 2.0 — delta desde a Fase 7 (Fase 20)

A análise original continua valendo e não é repetida aqui:
`dev-docs/mcp/upstream-proposal.md` (Fase 7) já inventaria o genérico,
ordena os MRs 1–5 e diz o que fica no fork. Esta pasta responde só o que
mudou com as Fases 8–20 e o que a 2.0 faz com isso: **a 2.0 é lançamento
do fork, não é a proposta upstream.** Confundir os dois queima os dois —
upstream não recebe "um produto", recebe fatias revisáveis.

## O que as Fases 8–20 acrescentaram, classificado

| Peça (fase) | Classe | Destino |
|---|---|---|
| Correções genéricas achadas pelos vídeos-prova (8–10) | propor | MR pequeno avulso, um por correção, sem mencionar vídeo |
| Transições/efeitos novos de `additions.md` (8–10) | caso a caso | só se genérico de verdade, com fallback documentado; padrão é ficar |
| App próprio `ultimate.quack.mcplive`, logo, instalador lado a lado (11) | fork | branding nunca vai upstream; é identidade do fork |
| Assinatura/auto-update multi-OS (12) | fork | infra de release do fork; upstream tem a dele |
| Presets de exportação por plataforma (13) | propor (dados) | preset é dado, não código: propor os genéricos ao catálogo upstream, sem a camada MCP |
| Catálogo/download de modelos de IA (14–15) | fork (por ora) | opinativo e com custo de manutenção/hosting; revisitar se upstream abrir essa frente |
| Benchmark público + CI visual (16) | propor (método) | o harness de regressão visual interessa a qualquer editor; propor o método, não a página |
| Mídia stock/buscadores no bin (17) | fork | licenças/serviços de terceiro = decisão de produto, não de editor |
| Scripts Python no editor + biblioteca (18) | propor depois | scripting embutido é genérico, mas é superfície grande: discussão antes, como o render CLI |
| Modo agêntico ao vivo / multiagente (19) | fork → MR 5c | entra só como fatia do servidor MCP, nunca antes dele |
| Site, launch kit, marketplace, telemetria opt-in (20) | fork | produto/ecossistema; telemetria upstream é tema KDE-wide, não nosso |

## Regras que a 2.0 não muda

- Nada é proposto sem os pré-requisitos da Fase 7 §4 (auditoria de carry
  de `kdenlive:mcp_id`, conformance nas duas eras, fuzzing). Lançar a 2.0
  não quita esses buracos; pelo contrário, usuário de verdade os expõe.
- Arquivo `.kdenlive` continua abrindo no upstream. Feature 2.0 que quebra
  isso precisa de fallback em `additions.md` ou não entra — upstream ou não.
- Defaults conservadores são negociáveis (MCP off, `BUILD_MCP` off no
  upstream); segurança não é: allowed-roots, confirmação e auditoria vão
  junto com qualquer fatia do servidor.
- Sem afiliação implícita: MCPLive é fork, não é "Kdenlive com MCP oficial"
  até o dia em que upstream disser que é.

## Arquivos

- `mr-stack.md` — a pilha de MRs atualizada, com gates e plano B por fatia.
- `discussion-draft.md` — rascunho (EN) da discussão pública, honesto sobre
  estado e manutenção; **não enviado**, placeholders marcados.
- `readiness.json` + `check_readiness.py` — gates de prontidão legíveis por
  máquina; hoje eles *devem* falhar (é o ponto: ninguém propõe no escuro).
