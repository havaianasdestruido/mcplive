<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Fase 19 — plano de integração do modo agêntico

Como juntar os 15 módulos produzidos em paralelo (a01–a15) numa árvore só,
em que ordem, onde cada um engata no código existente e o que pode quebrar.
Este documento é o plano do integrador (a16); ele não implementa nada.
Nenhum módulo foi compilado ainda — todos os REPORTs dizem o mesmo — então
a primeira compilação de cada onda é parte do plano, não um detalhe.

Fonte: `REPORT.md` de a01–a14 (lidos em 29/12/2026) + leitura dos pontos de
engate reais nesta árvore (`src/mcp/mcpgui.h`, `src/mcp/transaction.h/.cpp`,
`src/mcp/tools/toolregistry.h`, `src/mainwindow.cpp`, `src/CMakeLists.txt`,
`src/mcp/CMakeLists.txt`).

> **a15-conflict ainda não entregou**: sem `REPORT.md` e sem patch no momento
> deste plano. Ele entra na ordem abaixo como slot reservado; quando o
> REPORT chegar, conferir se o escopo real bate com o slot (conflito
> humano×agente) antes de mergear. Não mergear a onda final sem ele ou sem
> decisão explícita de cortar o módulo da Fase 19.

## O buraco central (resolver antes de qualquer fiação)

Nenhum dos 15 módulos é dono da **tool MCP `agentic`** nem do **objeto de
sessão** que liga/desliga o modo. Os goldens do a14 pinam um contrato que
hoje não existe em código nenhum:

- tool `agentic` com ações enable/disable/pause/resume/status/events;
- notificação `notifications/agentic/event` **depois** da resposta da tool
  que mutou (o `recv()` do harness não pula notificações — ordem pinada);
- enable/disable/pause/resume/status/events e leituras **não** emitem evento;
- mutação com modo ligado emite **exatamente um** evento; evento extra no
  meio quebra os steps seguintes dos goldens 69/70;
- pause **recusa** mutação com erro ensinando a retomar (não enfileira);
- tudo testável **headless** (`speed:"instant"` = sem delay de animação).

O a12 chegou à mesma conclusão pelo lado dos testes: não há `agentic.h`,
então o teste dele pina o substrato (transação/permissões/notificações) e
deixa o bloco da API agêntica comentado e guardado.

**Decisão 0 do integrador:** criar o módulo de glue que falta (sugestão:
`src/mcp/agentic.cpp/.h` + registro da tool, dono único) ou atribuir esse
papel a um módulo existente. Sem isso, os outros 14 são bibliotecas soltas:
o barramento (a01) não tem publicador, o gate (a05) não tem quem pause, o
painel (a04) não tem quem alimente, o pacing (a06) não tem quem produza
`VisualStep`. Todo o resto deste plano assume que esse glue existe e é o
**único** lugar que conhece todos os módulos; os módulos não se conhecem
entre si (foi assim que foram escritos, e é bom manter).

Outras decisões de contrato que os REPORTs deixam divergentes e precisam
fechar na onda 0, antes de fiar:

1. **Nomes de velocidade**: golden usa `realtime|fast|instant`, a06 usa
   `real-time|accelerated|instant` (com aliases `realtime`/`real_time`),
   a13 documenta tempo real/acelerado/instantâneo com tempo real como
   padrão, a06 tem `accelerated` como padrão. Fechar: vocabulário wire,
   padrão e aliases aceitos; ajustar golden ou a06, não os dois pela metade.
2. **Semântica do pause**: a05 recusa mutação (`agentic_paused`,
   retryable), a04 fala em "segurar o agente entre passos", a13 promete ao
   usuário "mutação em andamento termina, leituras continuam". As três são
   compatíveis se o contrato for: pause vale entre passos, mutação nova é
   recusada com erro retryable, leitura passa. Registrar isso; se o
   produto quiser fila/espera (`waitForResume` do a05), o golden 70 muda
   inteiro — decisão de produto, não do integrador sozinho.
3. **Quem extrai summary/ids/frame de cada mutação**: `runMutation` só
   conhece `name`, `args` e o `ToolResult`. Resumo legível, ids tocados e
   frame âncora (a01/a03/a07/a09/a10 todos querem) não saem da transação
   sozinhos. Opções: (a) convenção no `structured` do resultado das write
   tools (ex.: campos `ids`/`frame` quando houver), lida pelo glue;
   (b) mapa tool→extrator no glue. (a) escala melhor e não exige tocar
   todas as tools de uma vez — tool sem os campos gera evento genérico.
4. **`clientId` não chega à transação**: handler de tool recebe só `args`
   (`ToolDef::handler` em `toolregistry.h`); identidade/cor (a09) e
   atribuição de autoria precisam saber **qual cliente** chamou. Ou o
   dispatch (`mcpserver.cpp`/`mcpgui.cpp::onMessage`) carimba um contexto
   thread-local antes de `callTool`, ou a assinatura muda em todo lugar.
   Thread-local carimbado no dispatch é o caminho barato (tudo roda na
   thread principal, serial — ver `transaction.h`); documentar que é
   válido só durante a chamada.
5. **Evento depois da resposta**: publicar dentro de `runMutation` é
   **antes** da resposta JSON-RPC sair. Para cumprir o golden, o glue
   enfileira o evento durante a mutação e o dispatch faz flush da
   notificação depois de enviar a resposta. Consumidores internos (painel,
   highlight, auditoria) podem reagir na hora; só a notificação wire espera.

## Inventário (o que cada módulo entrega)

| # | Módulo | Arquivos novos | Depende de |
|---|--------|----------------|------------|
| a01 | events — barramento + ring 500 | `src/mcp/agenticevents.{h,cpp}` | nada (QtCore) |
| a02 | ghostcursor — cursor fantasma QML | `src/timeline2/view/qml/GhostCursor.qml`, `AgentOverlay.qml` | bridge QML (glue) |
| a03 | highlight — destaque temporário | `src/mcp/agentichighlight.{h,cpp}` | ids persistentes → itemId |
| a04 | panel — dock do agente | `src/mcp/agenticpanel.{h,cpp}` | sinais ligados pelo glue |
| a05 | pause — gate de mutação | `src/mcp/agenticgate.{h,cpp}` | hook na transação |
| a06 | speed — pacing da apresentação | `src/mcp/agenticpacing.{h,cpp}` | produtor de `VisualStep` + presenter |
| a07 | audit — JSONL, replay, export | `src/mcp/agenticaudit.{h,cpp}`, `dev-docs/mcp/agentic-audit.md` | choke points da transação |
| a08 | undo-step — desfazer por passo | `src/mcp/agenticundo.{h,cpp}` | registro por mutação (transação) |
| a09 | multicolor — identidade/cor por cliente | `src/mcp/agenticidentity.{h,cpp}` | connect/disconnect + nome do cliente |
| a10 | followcam — câmera segue o agente | `src/mcp/agenticfollow.{h,cpp}` | timeline atual + quem chama `follow()` |
| a11 | settings — preferências do modo | `src/mcp/agenticsettings.{h,cpp}`, `dev-docs/mcp/agentic-settings.md` | consumidores nos sinais |
| a12 | tests — substrato + aceite GUI | `tests/mcp/test_agentic.cpp`, `dev-docs/mcp/agentic-acceptance.md` | registro em `tests/CMakeLists.txt` |
| a13 | docs — guia do usuário | `dev-docs/mcp/agentic-mode.md` | rótulos finais da UI |
| a14 | golden — contrato wire 69/70 | `tests/mcp/golden/69-agentic-events.json`, `70-agentic-pause.json` | tool `agentic` (glue) |
| a15 | conflict — **sem entrega ainda** | ? | ? (slot: humano×agente) |
| a16 | integration — este plano | `dev-docs/mcp/agentic-integration-plan.md` | REPORTs a01–a14 |

Todos os módulos C++ pedem a mesma coisa ao integrador: uma linha em
`src/mcp/CMakeLists.txt` (`mcp/agentic*.cpp` na lista `kdenlive_SRCS`;
AUTOMOC cuida dos `Q_OBJECT`). Nenhum editou esse arquivo (posse). O a02
pede duas linhas na lista de QML de `src/CMakeLists.txt` (~linha 203, junto
de `PulsingAnimation.qml`/`GuidesMenu.qml`). O a12 pede registro em
`tests/CMakeLists.txt` (snippet exato no cabeçalho do `.cpp`).

## Ordem de merge (ondas)

Ordem de **merge** ≠ ordem de **ligar**: cada onda compila e passa nos
testes existentes com o modo agêntico ainda desligado/inexistente para o
usuário. Só a última onda expõe a tool e o toggle. Mergear fora de ordem
não quebra compilação (módulos são independentes), mas quebra a capacidade
de culpar a onda certa quando algo falhar — e algo vai falhar na primeira
compilação, porque nada foi compilado.

### Onda 0 — contrato (sem código de módulo)

Fechar as 5 decisões acima + criar o esqueleto do glue (`agentic.h/.cpp`
vazio o bastante para compilar, tool registrada respondendo status
desligado). Mergear já os goldens do a14 como **especificação** (eles vão
falhar até a onda final; marcar como esperado/skip no harness se ele tiver
esse mecanismo, senão segurar o merge deles para a onda 6 — decidir pelo
comportamento do CI, não por gosto).

### Onda 1 — fundação sem UI: a01, a11, a09

- **a01 events**: sem dependências; tudo consome. Publicador ainda não
  existe — mergear só o barramento + CMake.
- **a11 settings**: consumidores ligam depois; mergear a classe + doc.
  Conferir que os defaults batem com a decisão de velocidade da onda 0.
- **a09 identity**: registry puro; fiação de connect/disconnect fica para
  a onda 5 (mcpgui), mas o módulo entra já.

Verificação da onda: compila com `BUILD_MCP` ON e OFF (módulos agênticos
só entram com MCP ligado — conferir que nenhum header vaza para código
sempre-compilado), mcptest existente verde.

### Onda 2 — controle de fluxo: a05, a06

- **a05 gate**: mergear módulo; **ainda não** chamar de `transaction.cpp`
  (hook é onda 4, junto com os outros hooks da transação, num commit só
  revisável). Gate desligado por padrão = comportamento idêntico ao atual.
- **a06 pacing**: módulo puro (QtCore), presenter ainda é stub do glue.

### Onda 3 — registro e desfazer: a07, a08, a15 (slot)

- **a07 audit** e **a08 undo-step**: módulos + docs; os choke points na
  transação entram na onda 4.
- **a15 conflict**: se o REPORT chegar e for mesmo conflito humano×agente
  (revisão/autoria), ele pertence aqui — antes de ligar qualquer coisa que
  deixe humano e agente editarem juntos com o modo ligado. Se não chegar,
  registrar a ausência no PLAN.md e seguir sem ele (o substrato de
  `expected_revision`/`revision_conflict` já protege a corrida; a12 pina
  isso).

### Onda 4 — hooks na transação e no dispatch (o commit delicado)

Um commit só, pequeno e revisável, tocando `transaction.cpp`,
`mcpserver.cpp`/`mcpgui.cpp` (dispatch) e o glue. É aqui que o modo passa
a existir de verdade (ainda sem UI). Detalhe na seção de hooks abaixo.
Ao fim desta onda os goldens 69/70 têm que passar headless — esse é o
portão da onda.

### Onda 5 — janela viva: a03, a10, a02, a04 (+ fiação mcpgui/mainwindow)

- **a03 highlight**, **a10 followcam**: instanciados pelo controller,
  alimentados pelo glue a partir dos eventos da onda 4.
- **a02 ghostcursor**: QML + `AgentOverlay` no `Timeline.qml` + bridge.
- **a04 panel**: dock + sinais ligados (pause/speed/undo/next-step).
- Fiação de identidade (a09) em connect/disconnect e nome do cliente.

Portão: aceite manual A1–A11 do a12 na GUI real, com gravação. É a
primeira onda que o usuário **vê**; nada dela pode travar edição manual
(critério de aceite da Fase 19 no PLAN.md).

### Onda 6 — prova e papel: a12, a14, a13

- **a12**: registrar o teste, ativar/adaptar o bloco guardado da API
  agêntica agora que ela existe, rodar.
- **a14**: goldens 69/70 verdes no CI (se já não entraram na onda 0).
- **a13**: ajustar a doc do usuário aos rótulos/semânticas reais (lista de
  conferência no REPORT do a13: toggle, regimes de velocidade, pause,
  desfazer pela trilha, follow-cam, multicor, chaves KConfig) e só então
  considerar a doc verdade.
- `additions.md`: registrar o que é adição fora do MCP (overlay QML,
  painel, cursor — regra do Pato: tudo que não é MCP vai documentado lá).
  O a02 já pediu isso explicitamente.
- `PLAN.md`: marcar a Fase 19 conforme o que de fato pousou (não antes).

## Hooks por arquivo existente

### `src/mcp/transaction.cpp` — o choke point único

`runMutation` (linha ~96) e `runUndoStep` (~173) já concentram permissão,
`expected_revision`, dry_run, macro de undo, rollback e `auditLog`. Todos
os hooks de mutação entram aqui, nesta ordem dentro de `runMutation`:

1. **Gate de pausa (a05)** — logo após o check `busy`, **antes** de
   `DepthGuard`, `checkPermission` e do gate de revisão: pausa não pode
   queimar `confirm_token` de uso único nem validar revisão que fica velha
   esperando. Recusa → `auditLog(name, args, false)` + erro
   `agentic_paused`. Idem em `runUndoStep` (`name = "history " + action`).
   `runMutationNested` **não** consulta o gate (o macro externo já passou).
   dry_run: decidir na onda 0 se prévia passa pausado (recomendação: passa
   — é leitura disfarçada e alimenta o "próximo passo" do painel; mas o
   golden 70 precisa concordar).
2. **Snapshot p/ undo-step (a08)** — antes do macro, registrar o ponto da
   stack; no sucesso, `recordAgentStep` com o mesmo id de evento que a UI
   mostra. Sem bracket begin/end o watcher pode acusar o push do próprio
   agente como edição humana (o a08 documenta; lado seguro, mas barulhento
   — preferir o bracket).
3. **Publicação do evento (a01) + auditoria (a07) + atribuição (a09)** —
   só no sucesso real: nunca em dry_run, nunca em erro/rollback, nunca em
   leitura. `revision` = `currentRevision()` pós-ação. A notificação wire
   **não** sai daqui (ver decisão 5): enfileirar no glue para flush
   pós-resposta. Ferramentas que chamam `auditLog()` direto fora da
   transação (render/jobs/transcribe/interchange, segundo o a07) precisam
   do mesmo tratamento ou ficam fora da trilha — decidir e documentar
   quais entram; trilha com buraco silencioso é pior que trilha declarada
   parcial.
4. **Alimentar apresentação (a06/a03/a10/a04)** — o glue, ouvindo o
   barramento, monta `VisualStep`, chama `highlight()` (ids resultantes,
   nunca o id morto de um split; delete não destaca), `follow()` com o
   range de frames e atualiza o painel. Nada disso dentro de
   `runMutation`: apresentação é consumidora, não participante — se o
   presenter travar, a mutação já pousou e a resposta não espera animação
   (exceto o pacing segurar o **próximo** passo visual, nunca a tool).

Fora da transação, mas no mesmo espírito: undo/redo **do humano** na GUI
não gera evento de agente nem re-destaca (a03/a08); só marca autoria
(`attributeHuman`, a09) e pode disparar o selo "humano editou depois"
(a08). Troca/fechamento de documento chama `clear()` no highlight e
invalida o registro de undo-step (itemId e stack são por documento).

### `src/mcp/tools/toolregistry.h` / dispatch — onde a tool nasce

- Registrar a tool `agentic` via `ToolRegistry::addTool` no mesmo lugar
  onde as outras tools são registradas (factory compartilhada GUI/headless
  — o contrato headless do a14 exige que a tool exista nos dois modos;
  partes visuais viram no-op headless, gate/eventos/settings funcionam).
- `app_status`: mesclar campos novos via `appStatusFields()` ou no
  provedor — `agentic_gate` (a05), `agentic_settings` somente-leitura
  (a11; mudar setting é ação do humano, **não** tool do agente). Não
  quebrar os campos atuais (`mode/clients/revision/mutation_in_progress`,
  pinados pelo a12).
- Dispatch (`mcpserver.cpp`, e `McpGuiController::onMessage` no lado GUI):
  carimbar contexto do cliente (decisão 4) antes de `callTool` e fazer
  flush das notificações `agentic/event` **depois** da resposta
  (decisão 5). Conferir como `notifications.cpp` já coalesce
  `resources/updated` (a12 pina: rajada de 10 vira 1) — evento agêntico
  **não** pode coalescer do mesmo jeito, o golden conta um por mutação.

### `src/mcp/mcpgui.{h,cpp}` — dono da janela viva

`McpGuiController` já é o dono do servidor na GUI (opt-in `mcpEnabled`,
status bar, menu, um `Server` por cliente, dispatch serial na thread da
GUI). Ele vira também o dono dos objetos visuais da Fase 19:

- Instanciar highlight (a03), followcam (a10), pacing (a06) e painel
  (a04) — um por janela/documento, não singleton global solto. Singletons
  que já nascem assim (barramento a01, gate a05, identidade a09) precisam
  do primeiro toque na thread da GUI (afinidade; a01 e a05 documentam) —
  fazer isso no construtor do controller.
- `onClientConnected` → `AgenticIdentityRegistry::assign` (a09);
  `onClientDisconnected` → `release` + atribuição de desconexão. Nome
  real do cliente hoje só é validado em `protocol.cpp` e não é exposto ao
  host: repassar `clientInfo` do `initialize`/`_meta` até aqui é mudança
  em `mcpserver.*` (o a09 já avisou) — sem isso, cor funciona e nome cai
  para fallback.
- Toggle do modo agêntico ≠ toggle do servidor MCP: são dois interruptores
  (servidor ligado sem modo agêntico = comportamento Fase 3; modo
  agêntico sem servidor = nada acontece). Persistência via a11/KConfig,
  ação de menu junto das existentes, painel escondido até o modo ligar
  (sugestão do a04).
- `stop()`/desligar o MCP: derrubar clientes já acontece; somar limpar
  overlay/highlight/painel e soltar o gate (agente pausado com servidor
  desligado não pode travar a próxima sessão).

### `src/mainwindow.cpp` — toque mínimo

Hoje só cria o controller (`m_mcpGui = new Mcp::McpGuiController(this,
actionCollection())`, ~linha 225, sob `#ifdef BUILD_MCP`). Manter assim:
dock do painel (a04) é criado/registrado pelo controller usando a janela
que ele já recebe, não por código novo espalhado na mainwindow. Se o dock
precisar entrar no sistema de layouts/docks do Kdenlive (`pCore->buildDocks()`
e afins), isso é decisão da onda 5 com custo próprio — dock simples via
`addDockWidget` primeiro, integração com layouts depois se fizer falta.
Nada da Fase 19 pode existir com `BUILD_MCP` OFF além de QML inerte (ver
riscos).

### QML — `Timeline.qml` + overlay (a02/a03)

- Registrar `GhostCursor.qml`/`AgentOverlay.qml` em `src/CMakeLists.txt`
  (~linha 203) e instanciar `AgentOverlay` **dentro do conteúdo do
  scroll** da timeline (coords acompanham zoom/scroll; modo viewport-fixo
  fotografa coordenada e dessincroniza — limitação documentada do a02).
- Bridge: resolver `clipId → {x, y, width, height}` com `root.timeScale` e
  `Logic.getTrackYFromId` e chamar `flyAgentToClip`/`flyAgentToFrame`.
  Highlight (a03) exposto como context property `agentHighlights` ou
  property do `TimelineController` — escolher um caminho só; os dois
  existem no REPORT do a03 como opções, não como os dois.
- Overlay **não** sintetiza eventos QWidget/QML de input na timeline:
  viraria "humano" para a followcam e geraria cooldown (a10); se um dia
  sintetizar, envolver com `beginAgentGesture()/endAgentGesture()`.
- `agentsVisible` amarrado ao modo agêntico (a11 `show*`), velocidade do
  voo vinda do pacing/settings — uma fonte só de velocidade (a06 manda no
  ritmo dos passos; o voo do cursor é parte do passo, não um relógio
  paralelo com outro fator).

## Riscos

**Compilação (certeza de atrito, tamanho desconhecido).** 14 módulos,
zero compilados. Pontos que os próprios REPORTs marcam para conferir:
includes transitivos Qt6 e `qBound<qint64>` (a07), `QJsonArray::fromStringList`
e `tr()` const (a08), overloads `KConfigGroup::readEntry` e `Q_ENUM` em
`Q_PROPERTY` (a11), overload `currentIndexChanged(int)` (a04), moc de
`Q_OBJECT` em header novo via AUTOMOC (todos), metatype duplicado (a09,
inofensivo), clang-format não rodado (a09 e provavelmente todos), QML sem
qmllint (a02). Mitigação: ondas pequenas acima; corrigir no módulo dono,
não com gambiarra no glue.

**Contrato wire é o produto.** Golden 69/70 pinam ordem, contagem exata de
eventos e semântica de pause antes de existir implementação. Qualquer
"melhoria" durante a fiação (evento de leitura, coalescência, fila no
pause) quebra golden ou, pior, passa no golden e quebra cliente real que
não retenta `agentic_paused`. Mudança de contrato = mudar golden + doc
(a13) + este plano no mesmo commit.

**Threading e reentrância.** Tudo assume thread principal serial, mas
mutação que bombeia o event loop (ex.: `bin_import` esperando clip) já
causou reentrância real na Fase 3 (`busy` em `transaction.h`). Somar a
isso: sinal do barramento emitido fora do lock pode reentrar
(`publish` dentro de receiver), presenter do pacing pode enfileirar (a06
tratou), gate tem expiração preguiçosa com `const_cast` em métodos const
(a05). Regra: nenhum consumidor visual chama tool/mutação de volta; glue é
o único que escreve nos módulos a partir de eventos.

**Humano editando junto (o aceite da fase).** Followcam rouba vista se
errar o cooldown; zoom via `setScaleFactor` persiste zoom no projeto
(a10 documenta — comportamento igual ao fit-zoom atual, mas agora
disparado por agente); highlight pode brigar com a seleção real da
timeline (a03 é modelo separado justamente para não brigar — manter
separado); undo por passo sobre stack compartilhada pode desfazer edição
humana posterior se a confirmação do a08 for pulada na UI. Playback com
auto-scroll durante glide = câmera cede (intencional, a10). Sem follow
vertical nesta versão (root QML não expõe `setScrollPosY`) — não prometer
na doc.

**Headless × GUI.** Goldens exigem contrato sem janela; painel/cursor/
followcam são GUI. Se enable exigir GUI, goldens precisam de skip e o
contrato MCP fica intestável headless — o a14 marca isso como decisão da
integração. Recomendação deste plano: enable sempre funciona; sem janela,
apresentação é no-op e `speed:"instant"` é o caminho dos testes.

**`BUILD_MCP` OFF.** QML do overlay entra na lista geral de QML da
timeline; se `Timeline.qml` referenciar `AgentOverlay` incondicionalmente,
build sem MCP carrega overlay morto (aceitável se inerte e invisível) ou
quebra se o tipo não for registrado. Decidir na onda 5 e testar os dois
builds — o fork promete compilar sem MCP.

**Privacidade/auditoria.** Trilha JSONL (a07) grava resumo e ids de tudo
que o agente fez: definir local do arquivo, opt-out e redaction antes de
ligar por padrão (o módulo já traz redaction; o integrador decide o
default). Histórico do barramento (a01) e registro de undo (a08) são só de
sessão, nunca persistidos no projeto — manter assim; reabrir o projeto
perde o mapa passo→stack e passo antigo vira "desconhecido", não
desfazível (a08). Doc do usuário (a13) não pode prometer o contrário.

**Escopo vazando para a Fase 20.** Multicor (a09) e vários agentes já
nascem prontos para multi-agente pleno, que o PLAN.md põe na Fase 20.
Fase 19 aceita com um agente bem mostrado; cor por cliente entra porque
já existe, mas "vários agentes em tracks diferentes sem se atropelar" não
é critério de aceite aqui — não segurar a fase por isso.

**a15 ausente.** Sem REPORT, não dá para saber se conflito humano×agente
já está resolvido em código ou se é um buraco igual ao da tool `agentic`.
Tratar como risco aberto até entregar; a onda 3 é o último ponto barato
para encaixar.

## Portões de verificação por onda

| Onda | Portão |
|------|--------|
| 0 | decisões 1–5 registradas neste doc ou no glue; golden como spec |
| 1–3 | compila `BUILD_MCP` ON/OFF; mcptest existente verde; comportamento do usuário idêntico |
| 4 | goldens 69/70 verdes headless; pause recusa sem queimar token/revisão; evento 1× por mutação, depois da resposta |
| 5 | aceite manual A1–A11 (a12) na GUI real com gravação; edição manual nunca trava; dois builds (MCP ON/OFF) abrem a timeline |
| 6 | `test_agentic.cpp` registrado e verde com bloco agêntico ativo; doc a13 conferida contra a UI real; `additions.md` e `PLAN.md` atualizados |

Rollback de qualquer onda = reverter o commit da onda: módulos são
arquivos novos + linhas de CMake até a onda 4; da onda 4 em diante, o
toggle do modo agêntico desligado tem que devolver o comportamento da
Fase 3 exatamente (esse é o teste de rollback que importa, mais que o
`git revert`).
