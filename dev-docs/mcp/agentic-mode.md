<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Modo agêntico ao vivo (Fase 19)

O modo agêntico é a forma de **assistir o agente editar**: em vez de o
trabalho acontecer escondido num terminal, a janela do editor fica aberta
e cada mudança do agente aparece na timeline em tempo real, animada —
clipe sendo cortado, movido, efeito entrando — com um cursor fantasma
mostrando onde o agente está mexendo. Você pode editar junto, pausar o
agente, ver o passo atual e o próximo, e desfazer qualquer passo.

Este documento é o guia do usuário do modo agêntico. A base técnica —
como o servidor MCP roda dentro da GUI, o bridge stdio, o socket local e
a autenticação — está em [`gui.md`](gui.md); o modelo de segurança
completo, em [`security.md`](security.md). O modo agêntico **não muda**
nada disso: ele é uma camada de visualização e controle sobre o mesmo
servidor MCP da GUI, com as mesmas permissões e a mesma pilha de undo.

## Como ligar

Pré-requisitos: o MCP da GUI ligado e um cliente MCP conectado pelo
bridge, exatamente como na Fase 3 (ver [`gui.md`](gui.md)):

1. Abra o editor e o projeto que o agente vai editar.
2. Ligue o servidor MCP da GUI: ação de menu **"Enable MCP Server
   (mcplive)"** ou Configurações → MCP → "Permitir controle via MCP"
   (setting `mcpEnabled`, desligada por padrão). Na mesma tela, confira
   o modo de permissão (`mcpPermissionMode`): `read-only`, `edit`
   (padrão) ou `full`. A barra de status mostra `MCP: off`,
   `MCP: listening` ou `MCP: N clients`.
3. Conecte o cliente MCP com o bridge, como sempre:

   ```json
   {
     "mcpServers": {
       "mcplive": { "command": "kdenlive", "args": ["--mcp-bridge"] }
     }
   }
   ```

4. Ative o **modo agêntico** na janela do editor (painel do agente /
   Configurações → MCP). A partir daí, cada mutação que o agente fizer
   via MCP aparece animada na timeline, e o painel do agente passa a
   mostrar o passo atual, o próximo e a trilha do que já foi feito.

Para desligar, há três níveis, do mais leve ao mais forte:

- **Desligar só a visualização** (modo agêntico off): o agente continua
  editando pela GUI, mas sem cursor fantasma, sem animação e sem painel
  — o comportamento volta a ser o da Fase 3, com a timeline apenas
  refletindo o resultado final de cada chamada.
- **Pausar o agente** (ver abaixo): o cliente continua conectado, mas
  nenhuma mutação nova é aplicada até você retomar.
- **Desligar o MCP** ("Enable MCP Server (mcplive)" de novo, ou
  "Disconnect MCP Clients" para só derrubar os clientes): fecha o
  socket, apaga o arquivo de discovery e encerra qualquer sessão. É o
  corte total.

Dois avisos honestos sobre persistência:

- O opt-in do MCP da GUI é **persistido**: uma vez ligado, o servidor
  sobe sozinho em toda abertura seguinte do editor até você desligar.
  "Desligado por padrão" significa desligado até a primeira vez que
  você liga, não "pergunta toda vez".
- O modo agêntico, sozinho, **não abre listener nenhum** e não concede
  permissão nenhuma. Sem o MCP da GUI ligado, não há agente para
  assistir; com ele ligado, quem manda no que o agente pode fazer
  continua sendo o modo de permissão (`read-only`/`edit`/`full`) e as
  allowed-roots, não a visualização.

## O que você vê

Com o modo agêntico ligado e um agente trabalhando, a janela mostra:

- **Cursor fantasma do agente**: um cursor próprio, distinto do seu
  mouse, que se move até o clipe/track/região que o agente está
  editando e "clica" ali antes de a mudança aparecer. É um indicador
  visual — não é o seu mouse, não move o seu ponteiro e não clica em
  diálogos de verdade.
- **Destaque do alvo**: o clipe, track ou efeito tocado pelo passo
  atual ganha um destaque temporário (contorno/pulso) para você
  enxergar exatamente o que mudou, mesmo numa timeline cheia. Clipe
  cortado mostra o corte acontecendo; clipe movido desliza da posição
  antiga para a nova; efeito entrando aparece sobre o clipe.
- **Painel do agente**: o passo atual em linguagem legível (ex.:
  "cortando `entrevista.mp4` em 00:01:12", "aplicando efeito de cor em
  `take-3`"), o próximo passo quando o agente já o anunciou, e os
  controles de pausar/retomar e de velocidade. Chamadas que não têm
  representação na timeline (importar para o bin, renderizar, salvar,
  transcrever) aparecem aqui como passo, mesmo sem animação na
  timeline.
- **Trilha/auditoria visual**: a lista do que o agente já fez nesta
  sessão, passo a passo, na ordem. Cada item corresponde a um passo de
  undo nomeado (ver "Desfazer") e pode ser inspecionado; é a versão
  visual do log de auditoria que o servidor já grava (ver
  "Privacidade").
- **Vários agentes, várias cores**: se mais de um cliente MCP estiver
  conectado e editando ao mesmo tempo, cada agente ganha uma cor
  própria — cursor, destaque e itens da trilha usam a cor do autor,
  para dar para distinguir quem fez o quê. As chamadas continuam
  serializadas na thread principal: não existe edição simultânea de
  verdade, só intercalada, e a animação mostra essa intercalação.
- **Câmera que segue (opcional)**: com o follow-cam ligado, a vista da
  timeline acompanha o cursor do agente (rola/zoom para manter o passo
  atual visível). Desligado, a sua vista fica onde você deixou e só o
  destaque indica onde o agente está. Mexer na timeline manualmente
  não desliga o agente; no máximo você perde o passo de vista até o
  próximo destaque.

O que o modo agêntico **não** mostra: o raciocínio do modelo, o prompt
que você escreveu no cliente, nem chamadas de leitura puras em detalhe
(ler a timeline, pedir um frame de preview) — leituras aparecem no
máximo como atividade no painel, sem cursor fantasma passeando, para a
animação continuar significando "o projeto mudou aqui".

## Editar junto

O editor continua **totalmente editável** enquanto o agente trabalha:
você pode cortar, mover, aplicar efeito e salvar no meio da sessão.
Humano e agente editam o mesmo documento, com a **mesma pilha de
undo**.

Para ninguém atropelar ninguém, vale a regra da Fase 3: toda mutação do
agente aceita `expected_revision`; se a revisão mudou desde a leitura
dele (você editou, outro agente editou), a chamada falha com
`revision_conflict` e o agente precisa reler o estado antes de repetir.
Na prática: se você mexer exatamente onde o agente ia mexer, ele recebe
um erro estruturado e se adapta, em vez de sobrescrever o seu trabalho
em silêncio. Conflitos aparecem na trilha como passo recusado, com o
motivo.

## Pausar, retomar e parar

- **Pausar** congela o agente **entre passos**: a chamada que já está
  sendo aplicada termina (uma mutação é transacional — ou aplica
  inteira, como um passo de undo, ou não aplica), e as chamadas
  seguintes ficam seguradas até você retomar. O painel mostra o estado
  pausado e quantos passos estão esperando. Pausar não desconecta o
  cliente nem perde o contexto da sessão.
- **Retomar** libera a fila: os passos segurados são aplicados em
  ordem, animados como de costume. Se, enquanto pausado, você editou o
  projeto na mão, os passos retomados passam pela mesma checagem de
  revisão — os que ficaram obsoletos falham com `revision_conflict` em
  vez de aplicar por cima da sua edição.
- **Parar de vez** é desconectar: "Disconnect MCP Clients" derruba os
  clientes mantendo o servidor ligado; desligar o MCP fecha tudo. O
  agente percebe a queda como erro de transporte no cliente dele; o
  projeto fica exatamente no estado do último passo aplicado, e tudo o
  que foi feito continua desfazível pelo undo.

Limites do pause, sem maquiagem:

- Pause **não interrompe** uma mutação no meio nem um render já
  rodando: render é um job em processo separado, e pausar o agente não
  pausa o job (cancele o job pelo painel de render/jobs, como faria
  com um render seu). O mesmo vale para transcrição e outras tarefas
  longas já disparadas.
- Pause segura **mutações**; leituras do agente (consultar a timeline,
  status) podem continuar, para o cliente não ficar cego enquanto
  espera. Se a intenção é o agente não ver nem tocar em nada, o botão
  certo é desconectar.
- Se o cliente MCP tiver timeout próprio curto, uma pausa longa pode
  fazer o cliente desistir da chamada segurada. Isso é comportamento do
  cliente, não do editor; o passo não é aplicado pela metade em nenhum
  caso.

## Desfazer

Cada mutação do agente é **um passo nomeado** na mesma pilha de undo da
GUI. Desfazer funciona de três jeitos:

- **Ctrl+Z / Ctrl+Shift+Z** como sempre: desfaz/refaz o passo mais
  recente, seja ele seu ou do agente. O nome do passo na pilha diz o
  que foi e quem fez.
- **Pela trilha do painel**: cada item da trilha visual aponta para o
  seu passo de undo; desfazer a partir dali volta o projeto ao estado
  anterior àquele passo. Como a pilha é única e linear, desfazer um
  passo antigo desfaz também tudo o que veio depois dele — inclusive
  edições suas feitas depois. Não existe "desfazer só o passo 3
  mantendo o 4 e o 5": isso seria reescrever a história do projeto, e
  o editor não finge que consegue.
- **Pelo próprio agente**: a tool `history` (`list`/`undo`/`redo`)
  expõe a mesma pilha ao cliente MCP, respeitando o modo de permissão.

O que undo **não** desfaz, no modo agêntico como fora dele:

- Arquivos já escritos em disco: render concluído, projeto salvo,
  exportação (OTIO, legendas, áudio extraído). Desfazer a edição não
  apaga o arquivo gerado.
- Operações marcadas como não-desfazíveis nas tools (ex.: deletar uma
  sequência, que exige o fluxo de confirmação justamente por isso).
- O que o agente já **leu**: desfazer não "desvê" um frame de preview
  ou uma transcrição que já foi para o cliente (ver "Privacidade").

Dica prática: antes de deixar um agente fazer uma leva grande de
edições, salve o projeto. Undo cobre os passos da sessão, mas um
arquivo salvo é o ponto de retorno que sobrevive a fechar o editor.

## Velocidade da animação

A velocidade é configurável no painel do agente (e nas Configurações →
MCP), em três regimes:

- **Tempo real** (padrão): o cursor fantasma se move e cada mudança é
  animada num ritmo legível, pensado para acompanhar o que está
  acontecendo passo a passo.
- **Acelerado**: as animações ficam curtas e diretas — dá para ver
  onde cada passo bateu sem esperar o cursor passear. Bom para levas
  longas e repetitivas (muitos cortes, muitos clipes).
- **Instantâneo**: sem animação. O resultado de cada chamada aparece
  direto na timeline, como na Fase 3; sobram o painel, a trilha e os
  destaques mínimos de onde mudou. É o modo certo para projeto enorme,
  máquina fraca, ou quando você só quer o registro sem o teatro.

A regra que vale nos três: **a animação nunca atrasa nem bloqueia a
edição**. Ela é visualização do que já foi aplicado (ou está sendo
aplicado) na thread principal; se o agente disparar passos mais rápido
do que a animação consegue mostrar, os passos visuais são agrupados/
encurtados para a tela alcançar o estado real, em vez de a fila visual
virar um atraso crescente. Em outras palavras: a timeline que você vê
é sempre o estado verdadeiro do projeto; a animação é a narração dele,
e narração atrasada é cortada, não acumulada.

Quem prefere menos movimento pode usar o instantâneo como padrão
permanente — o painel e a trilha continuam contando a história sem
cursor passeando nem zoom automático (combine com o follow-cam
desligado).

## Privacidade

O modo agêntico não cria nenhum canal novo de saída de dados. O que
vale é o modelo da Fase 3, resumido aqui; o detalhe está em
[`security.md`](security.md):

- **Opt-in e local**: desligado, não há listener nenhum — nenhum
  socket, nenhum arquivo de discovery, nenhuma porta. Ligado, o
  servidor escuta num **socket local do usuário** (`QLocalServer` com
  `UserAccessOption`); o modo GUI não abre porta TCP nem aceita
  conexão de rede.
- **Autenticação**: ao ligar, a GUI escreve
  `$XDG_RUNTIME_DIR/mcplive-mcp.json` com permissão **0600**, contendo
  o nome do socket e um token de sessão (gerado a cada partida do
  servidor, nunca gravado em log). Cliente sem o token, ou que não
  autentica em 5 segundos, é desconectado sem receber mensagem MCP
  nenhuma. Quem consegue ler esse arquivo já é o mesmo usuário do
  sistema — o token protege contra outro processo local que adivinhe o
  nome do socket sem ler o arquivo.
- **Sem telemetria**: não há upload, analytics nem "phone home" em
  nenhum caminho do MCP. A animação, o painel e a trilha são
  renderizados localmente, na sua janela; nada da sua tela é gravado
  ou transmitido pelo editor.
- **O que o agente vê é o que as tools retornam**: estrutura do
  projeto e da timeline, metadados de mídia, e — só se o agente pedir
  e a permissão deixar — frames de preview e transcrições. Isso vai
  para o **cliente MCP que você conectou** (e, conforme o cliente, para
  o provedor do modelo dele). Essa parte está fora do controle do
  editor: escolha o cliente como escolheria qualquer ferramenta que
  lê os seus arquivos. O modo agêntico não amplia esse conjunto; ele
  só mostra, para você, o que está sendo feito.
- **Permissões continuam mandando**: `read-only` não muta nada (o modo
  agêntico vira só observação de leituras), `edit` edita o projeto,
  `full` libera o resto; allowed-roots limitam quais pastas o agente
  pode ler/escrever; operação destrutiva continua pedindo confirmação
  (elicitation quando o cliente suporta, senão `confirm_token`).
  Ligar a visualização não afrouxa nenhuma dessas travas.
- **Auditoria local**: toda chamada de tool é registrada — uma linha
  JSON compacta por chamada no stderr do processo e, se
  `MCPLIVE_MCP_AUDIT_LOG` apontar para um arquivo, também nele
  (append). A trilha visual do painel é a versão legível desse
  registro para a sessão atual; o arquivo é o registro que sobrevive
  ao fechar a janela. Trate o log de auditoria como dado seu: ele
  contém nomes de ferramentas, argumentos resumidos e caminhos de
  arquivo do seu projeto.
- **Conteúdo da mídia é dado, não instrução**: nomes de arquivo,
  metadados, legendas e transcrições de mídia de terceiros são texto
  que o agente lê e poderia tentar obedecer (prompt injection). O
  servidor rotula esse conteúdo como não confiável, mas rótulo não é
  garantia — as garantias de verdade são as mecânicas: permissão,
  roots, confirmação, pause e undo. Assistir o agente trabalhando é,
  inclusive, uma defesa a mais: passo estranho aparece na sua frente,
  e o botão de pausar está a um clique.

## Limitações honestas

- **A animação é narração, não prévia.** O passo é aplicado pela mesma
  transação de sempre e a animação mostra o que aconteceu; ela não é
  um "aprovar antes de aplicar". Para revisar antes, use `dry_run`
  nas tools que suportam, o modo `read-only`, ou pause e libere passo
  a passo. Confirmação prévia existe onde sempre existiu: operações
  destrutivas.
- **Nem toda tool tem coreografia.** Edições de timeline (cortar,
  mover, inserir, efeito, transição, keyframe) animam no lugar.
  Operações de bin, projeto, render, transcrição e exportação aparecem
  como passo no painel e na trilha, sem cursor fantasma — não há onde
  o cursor "clicar" de forma honesta.
- **O cursor fantasma não é um usuário.** Ele não arrasta com precisão
  de mouse, não abre menus nem diálogos, e a trajetória dele é uma
  interpolação legível entre alvos, não a gravação de um gesto real.
  Se a animação parecer "limpa demais", é porque ela é desenhada a
  partir do passo aplicado, não filmada.
- **Pause é entre passos, não no meio.** Mutação em andamento termina;
  render/transcrição já disparados continuam; cliente com timeout
  curto pode desistir de chamada segurada (ver "Pausar").
- **Undo é linear e compartilhado.** Não dá para desfazer um passo do
  meio mantendo os seguintes, nem separar "só os passos do agente" dos
  seus numa pilha própria. Desfazer pela trilha volta tudo o que veio
  depois, de qualquer autor.
- **Vários agentes = intercalação, não paralelismo.** Cores distinguem
  os autores, mas as mutações são serializadas e disputam a mesma
  revisão; dois agentes editando a mesma região vão gerar
  `revision_conflict` um para o outro, e cabe aos clientes reler e
  tentar de novo. O modo agêntico mostra o conflito; não o resolve.
- **Uma janela, um projeto.** O modo agêntico assiste ao projeto aberto
  naquela janela. Trabalho headless (`--mcp`, `--mcp-http`) não tem
  janela e portanto não tem modo agêntico — para assistir, o agente
  precisa estar conectado via bridge na GUI.
- **Custo de tela.** Animação, destaque e follow-cam são trabalho de
  UI na thread principal, a mesma que aplica as edições. Em projeto
  muito grande ou máquina fraca, prefira acelerado ou instantâneo; a
  edição em si não fica mais lenta por causa da visualização, mas a
  sensação de fluidez da janela pode ficar.
- **A trilha é da sessão.** Fechou a janela, a trilha visual some; o
  que persiste é o log de auditoria (se configurado) e a pilha de undo
  enquanto o projeto estiver aberto. A trilha também não é um
  relatório exportável nem substitui salvar o projeto.
- **Sem garantia sobre o cliente.** O editor mostra e controla o que
  chega pelo socket; o que o cliente MCP faz com as respostas (para
  qual modelo manda, o que guarda) é política do cliente e do
  provedor dele, não do mcplive.

## Problemas comuns

- **O bridge falha ao conectar** ("sem GUI com MCP ligado"): o MCP da
  GUI está desligado, ou o editor não está aberto. O bridge não abre a
  GUI por você — ligue o MCP na janela aberta e tente de novo.
- **Agente conectado, mas nada anima**: confira se o modo agêntico
  (visualização) está ligado, se a velocidade não está em instantâneo,
  e se o agente está mesmo editando — sessão em `read-only` ou só
  fazendo leituras não gera animação de timeline.
- **O agente parou no meio**: pode ser pause esquecido ligado (o
  painel mostra), `revision_conflict` repetido porque você está
  editando a mesma região, ou confirmação destrutiva esperando
  resposta no cliente. A trilha mostra o último passo e o motivo da
  recusa, quando houve.
- **Quero parar tudo agora**: pause para segurar os próximos passos;
  "Disconnect MCP Clients" para derrubar a sessão; desligar o MCP
  para fechar o socket e apagar o discovery. Depois, Ctrl+Z quantas
  vezes precisar — ou volte pela trilha até antes da leva do agente.

## Para desenvolvedores

O modo agêntico consome os mesmos eventos de mutação que alimentam a
auditoria e as notificações de revisão (`notifications/resources/updated`
para clientes inscritos): cada passo aplicado, recusado ou desfeito
vira um evento com autor, ferramenta, alvo e revisão resultante, e a
UI (cursor, destaque, painel, trilha) é só uma assinante desses
eventos. Quem for estender: animação nova entra como apresentação de
um evento existente, nunca como caminho paralelo de mutação — a
transação, a permissão e o undo continuam sendo os de
[`gui.md`](gui.md) e [`security.md`](security.md), e nenhuma animação
pode segurar a thread principal esperando o relógio visual.
