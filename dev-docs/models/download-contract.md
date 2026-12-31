<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Contrato de download e execução de modelos (Fase 14)

Requisitos para a implementação; nada disto existe como código nesta árvore
além dos fluxos herdados listados em `catalog.md`.

## Entrada do catálogo

Cada modelo é uma entrada declarativa (exemplo em `catalog.example.json`):
`id` estável e nunca reciclado, tarefa, versão dos pesos, artefatos com URL
+ tamanho + SHA-256, licença dos pesos com link, dependências por plataforma
e hardware mínimo. O catálogo embutido é versionado com o app; atualização
remota do catálogo, se existir, é assinada e nunca troca URL/hash de uma
entrada já instalada sem mostrar a mudança ao usuário.

## Download

- **Job, não bloqueio:** baixar é job com progresso real (bytes/total),
  cancelamento e retomada (range request quando o servidor suporta; quando
  não suporta, recomeça dizendo isso). A GUI nunca trava esperando rede.
- **Integridade antes de uso:** SHA-256 conferido ao fim do download e na
  primeira execução; hash divergente = artefato descartado e erro claro,
  nunca "tenta rodar assim mesmo".
- **Espaço e custo antes:** tamanho de download e em disco mostrados antes
  de começar, com checagem de espaço livre. Modelo de nuvem (opt-in) mostra
  custo estimado antes de enviar qualquer mídia.
- **Instalação atômica:** baixa para diretório temporário próprio do app e
  só vira "instalado" após verificação; falha no meio não deixa modelo
  meio-instalado que a UI lista como pronto. Desinstalar remove pesos e
  dependências exclusivas, sem tocar projetos.
- **Offline é estado normal:** sem rede, o catálogo mostra o que está
  instalado e o que falta, sem erro modal nem tentativa silenciosa em loop.

## Dependências Python

O ponto historicamente bugado (Fase 14, sobretudo Windows). Regras:
ambiente isolado por família de modelo (nunca o Python do sistema), versões
fixadas por plataforma (as variantes `requirements-cuda*.txt` atuais mostram
por quê), instalação também como job com log legível, e erro que ensina a
correção (driver, versão de Python, espaço) em vez de despejar traceback de
pip. Se a dependência não puder ser instalada, o modelo aparece como
indisponível com o motivo — não some da lista nem finge funcionar.

## Exposição via MCP (proposta, Fase 15)

Uma tool composta, seguindo o padrão das existentes (ações, jobs, IDs):

- `ai_models` com ações `list` (instalados/disponíveis, tamanho, licença,
  estado), `download` (retorna `job_id`), `remove` e `run` (job com
  progresso/cancelamento; resultado aplicado como clip/legenda/efeito com
  undo nomeado, ou devolvido como arquivo/JSON quando não for edição).
- Baixar modelo é escrita fora do projeto: exige o mesmo nível de permissão
  e confirmação das outras mutações, respeita as raízes configuradas para o
  cache quando aplicável e fica registrado na auditoria.
- Parâmetros com os mesmos nomes da GUI e dos scripts (Fase 18), para humano
  e agente usarem a mesma coisa.

## Aceite (herdado do PLAN.md)

Baixar modelo de transcrição e dependências Python do zero no Windows (e
Linux/macOS) sem gambiarra manual; falha simulada no meio retoma ou ensina o
passo; cada modelo novo demonstrado via MCP num vídeo-prova, com tamanho,
licença e hardware mínimo documentados no catálogo.
