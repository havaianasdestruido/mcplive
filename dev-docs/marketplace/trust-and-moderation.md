<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Confiança, revisão e moderação

Um marketplace de scripts é distribuição de código executável para a máquina
de quem edita vídeo. O desenho abaixo assume isso sem eufemismo; nada disto
existe ainda (sem servidor, sem equipe de revisão, sem termos publicados).

## Níveis de confiança (mostrados na UI, sem ambiguidade)

1. **Curado** — publicado ou revisado pela equipe do MCPLive, código lido,
   permissões conferidas contra o comportamento.
2. **Revisado** — terceiro, mas a versão específica passou por revisão
   humana (código, licença, permissões declaradas × usadas).
3. **Comunidade** — publicado sem revisão; a UI diz isso em texto claro e a
   instalação pede confirmação extra. Nunca usar selo/ícone que pareça
   endosso.

Revisão vale para a **versão**, não para o autor para sempre: atualização de
pacote revisado volta a "comunidade" até ser revisada, ou a UI mostra
"versão anterior revisada, esta não".

## Submissão e licença

- Licença SPDX obrigatória e arquivo de licença no pacote; modelo declara
  também a licença dos pesos, que pode ser mais restritiva que a do código.
- Autor declara que tem direito de distribuir código e pesos; pacote que
  embute mídia/modelo de terceiro sem licença é recusado/removido.
- Checagens automáticas na submissão: manifest válido, hash confere, sem
  binário escondido, permissões dentro do vocabulário, tamanho dentro do
  limite. Automação barra o óbvio; não substitui revisão humana nos níveis
  1–2.

## Remoção, abuso e incidentes

- Canal de denúncia dentro da tela do pacote e processo de remoção com
  registro público do motivo (malware, licença, abuso), sem apagar o
  histórico de versões já instaladas silenciosamente.
- Pacote removido por segurança: quem tem instalado recebe aviso claro na
  próxima abertura e opção de desinstalar; o app não executa nem atualiza o
  pacote depois da remoção. Revogação remota de código já instalado é
  decisão de produto a tomar explicitamente, não comportamento escondido.
- Avaliações/downloads não podem ser comprados nem inflados pelo autor;
  ordenação padrão não é "quem pagou", e qualquer destaque pago — se um dia
  existir — é rotulado como tal.

## O que o marketplace não faz

Não hospeda modelo sem licença clara, não promete sandbox que não existe,
não instala dependência do sistema sem mostrar, não coleta telemetria de uso
de pacote sem opt-in (fatia a13) e não vira canal de atualização do próprio
app (isso é a fatia a08, com assinatura própria).
