<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Atualização automática

Desenho; nenhum código de update existe nesta árvore.

## Por canal (quem atualiza é o canal, não o app brigando com ele)

| Instalação | Mecanismo |
|---|---|
| Flatpak / Snap / loja | O próprio canal; o app no máximo avisa que há versão nova |
| AppImage | Informação de update embutida (zsync/AppImageUpdate) apontando para a release oficial |
| Windows instalador | Verificador próprio que baixa o instalador assinado e o executa com consentimento; MSIX atualiza pelo mecanismo do pacote |
| macOS `.dmg` | Verificador próprio que baixa o `.dmg` notarizado; troca do `.app` só com o app fechado e consentimento |

## Manifesto de update

Um arquivo pequeno por canal/plataforma (exemplo em
`update-manifest.example.json`), servido por HTTPS e **assinado** com chave
própria do canal de update (separada da de assinatura de artefato quando a
plataforma permitir). Contém: versão, canal, URL do artefato, tamanho,
SHA-256, versão mínima da qual dá para atualizar direto e link das notas.
Cliente que não consegue verificar a assinatura do manifesto ignora o
manifesto — não "confia no HTTPS e segue".

## Comportamento

- Verificar: opt-in na primeira execução (ou desligado por padrão com botão
  "verificar agora"); frequência moderada, sem telemetria embutida na
  checagem além do necessário (ver fatia a13).
- Avisar: versão nova aparece com resumo e link das notas, incluindo
  mudanças incompatíveis; adiar é opção de primeira classe ("lembrar
  depois", "pular esta versão").
- Baixar: como job com progresso/cancelamento, conferência de hash e
  assinatura antes de qualquer execução.
- Instalar: só com consentimento, fora de edição/render em andamento, e
  nunca reiniciando o editor por conta própria com projeto aberto sem
  salvar. Atualização que exige migração de config/projeto diz isso antes.
- Rollback: manter o instalador/artefato anterior acessível e documentar
  como voltar; se a versão nova quebra na abertura, o caminho de volta não
  pode depender dela funcionando.
- MCP: agente não dispara update do app por tool; no máximo lê a versão
  instalada. Atualizar o editor no meio de uma sessão de agente é exatamente
  o tipo de surpresa que o modo agêntico (Fase 19) não pode ter.

## Aceite

Numa máquina limpa por plataforma publicada: instalar a versão N, receber o
aviso da N+1, atualizar com consentimento, abrir o mesmo projeto e editar;
simular manifesto adulterado e artefato com hash errado e ver os dois serem
recusados sem tocar a instalação atual.
