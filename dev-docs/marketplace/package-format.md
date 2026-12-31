<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Formato de pacote do marketplace

Desenho para implementação futura; nenhum código nesta árvore lê este
formato. Exemplo em `manifest.example.json`.

## Pacote

Um pacote é um arquivo compactado com um `manifest.json` na raiz, o código
(script) ou a entrada de modelo, README e arquivo de licença. Regras:

- `id` em reverse-DNS do autor (ex.: `org.exemplo.cortar-silencios`),
  imutável depois de publicado; nome de exibição pode mudar, id não.
- Versão semântica do pacote + faixa de compatibilidade do MCPLive
  (`mcplive_min`/`mcplive_max`); fora da faixa, a instalação é recusada com
  explicação, não tentada "na sorte".
- SHA-256 do pacote publicado no índice; o cliente confere antes de
  descompactar. Índice e pacote servidos por HTTPS; espelho não pode trocar
  conteúdo sem quebrar o hash.
- Tamanho máximo e lista de tipos de arquivo permitidos por categoria;
  binário executável dentro de pacote de script é recusado na submissão
  (dependência nativa entra como dependência declarada, não escondida).

## Manifest

Campos obrigatórios: `id`, `version`, `kind` (`script` ou `model`),
`display_name`, `description`, `author`, `license` (SPDX), `permissions`,
`compatibility` e, por tipo: para script, parâmetros com os mesmos nomes na
CLI, na UI e no MCP (contrato da Fase 18/a04); para modelo, a entrada
completa do catálogo da a05 (artefatos com hash, licença dos pesos, hardware
mínimo). Campo obrigatório faltando = pacote recusado na submissão, não
"instala e vê".

## Permissões declaradas

Vocabulário fechado e legível por humano, por exemplo: `project.read`,
`project.edit`, `files.read`, `files.write`, `network`, `subprocess`,
`models.download`. A tela de instalação traduz cada uma em frase simples
("pode acessar a rede", "pode executar programas externos"). Mudança de
permissão numa atualização exige consentimento novo, com o diff mostrado —
atualização silenciosa que amplia permissão é proibida. Repetindo o aviso
central: declarar não isola; script aprovado continua sendo código de
terceiro rodando na máquina do usuário.

## Instalação e atualização

- Instala em diretório próprio do usuário, versionado lado a lado; ativar
  uma versão é troca de ponteiro, e voltar à anterior é um clique (rollback
  quando a atualização quebra).
- Instalação atômica: baixa, confere hash, descompacta em temporário e só
  então aparece como instalado. Falha no meio não deixa pacote fantasma.
- Atualização automática só opt-in, nunca para pacote que ampliou permissão,
  e nunca durante edição/render em andamento.
- Via MCP, listar/instalar segue as mesmas regras de permissão e auditoria
  das outras mutações; agente não instala pacote de terceiro sem a mesma
  confirmação que a GUI pediria.
