<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Aceite E2E da 2.0 (Fase 20)

O aceite é a frase do PLAN.md, transformada em teste:

> Uma pessoa baixa o MCPLive 2.0 em qualquer sistema, instala ao lado do
> Kdenlive, pede pro agente montar um vídeo vendo ele trabalhar na
> janela, baixa um clipe stock e um modelo de legenda, exporta — sem
> abrir terminal e sem gambiarra.

Se qualquer passo exigir terminal, editar config na mão, ou conhecimento
de quem desenvolveu, o aceite **falhou** — mesmo que "funcione". Quem
executa não pode ser quem implementou a fatia testada.

## Arquivos

| Arquivo | O quê |
|---|---|
| `e2e-plan.md` | cenários, critérios de entrada/saída, severidade, evidência |
| `matrix.json` | casos legíveis por máquina (id, SO, prioridade, esperado) |
| `run_checklist.py` | valida a matriz e gera o relatório de sign-off a partir dos resultados |
| `sign-off-template.md` | folha de assinatura da release |

## Como rodar

```sh
python3 dev-docs/acceptance/run_checklist.py --validate
# preencher resultados.json: {"A1-linux": "pass", ...}  (pass|fail|blocked|skip)
python3 dev-docs/acceptance/run_checklist.py --results resultados.json --out sign-off.md
```

Regra de saída: qualquer caso `P0` em `fail`/`blocked`/`skip` (ou sem
resultado) = **não lança**. O script sai com código 1 nesse caso; não é
burocracia, é o portão que o launch kit (`launch-kit/README.md`) espera.
