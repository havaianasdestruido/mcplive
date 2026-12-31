<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Fase 19 — Modo agêntico ao vivo: plano de aceite da GUI

Plano de aceite **manual** do modo agêntico (PLAN.md, Fase 19): o agente
edita via MCP com a janela do editor aberta e cada mudança aparece
animada na timeline — cursor fantasma, passo atual/próximo, pausar e
retomar, velocidade configurável, desfazer qualquer passo — sem travar
a edição manual do humano.

Este documento é o roteiro que um humano executa na GUI real. O que dá
para provar sem GUI está automatizado em `tests/mcp/test_agentic.cpp`
(substrato: atividade observável, `app_status`, corrida
humano×agente, serialização, read-only, notificações coalescidas,
gates do undo). Animação, cursor e sensação de "não trava" **não**
são prováveis headless — fingir que são seria pior que não testar.

> Estado na escrita (a12-tests): a superfície agêntica da GUI ainda
> não existe nesta árvore (sem `src/mcp/agentic.h`, sem tool
> agêntica). Os cenários abaixo são o critério de aceite para quando
> ela pousar; a seção "Contrato proposto" fixa os nomes que o bloco
> guardado de `test_agentic.cpp` espera. Se a implementação pousar
> com outros nomes, ajuste os nomes — não as semânticas.

## Pré-condições

- Build com MCP na GUI (Fase 3) funcionando: servidor opt-in ligado
  (Configurações → MCP → "Permitir controle via MCP"), modo de
  permissão `edit`, cliente conectado via `kdenlive --mcp-bridge`.
  Ver `gui.md`.
- Projeto de teste descartável com: 2 tracks de vídeo, 1 de áudio,
  pelo menos 4 clipes com nomes distintos, 1 efeito aplicado, espaço
  livre no fim da timeline. Salvar uma cópia `agentic-acceptance.kdenlive`
  e trabalhar numa cópia — o aceite desfaz/refaz coisas.
- Um cliente MCP capaz de mandar uma sequência roteirizada de
  mutações com pausa entre elas (script ou agente instruído passo a
  passo). Sequência canônica usada nos cenários:
  1. mover um clipe de lugar;
  2. cortar (split) um clipe em dois;
  3. aplicar um efeito num clipe;
  4. adicionar um título;
  5. ajustar volume de um clipe de áudio.
- Gravação de tela ligada (evidência) e relógio visível ou timestamps
  no log de auditoria, para conferir ordem e latência.
- Anotar antes de começar: revisão inicial (`app_status`), versão do
  binário/commit, sistema operacional, modo de permissão.

## Como registrar resultado

Para cada cenário: **Passou / Falhou / Bloqueado**, evidência
(timestamp da gravação ou screenshot), e se falhou, o que aconteceu
vs. o esperado. Um cenário só passa se **todos** os "Esperado"
acontecerem. Falha em qualquer cenário marcado **[bloqueante]**
impede o aceite da fase.

## Cenários

### A1. Abrir o modo agêntico [bloqueante]

1. Com a GUI aberta e MCP ligado, conectar o cliente pelo bridge.
2. Ativar o modo agêntico pela entrada prevista na UI (menu/painel).

Esperado:

- A janela continua a mesma janela do editor (não abre um segundo
  processo nem um visualizador separado).
- Surge a indicação visual do modo agêntico: quem está conectado,
  estado (ocioso/trabalhando/pausado) e onde pausar/desconectar.
- Com nenhum cliente conectado, o modo agêntico não mostra atividade
  fantasma nem bloqueia nada.
- Desligar o MCP (Fase 3) encerra o modo agêntico junto: indicador
  some, cliente cai, bridge passa a falhar. Sem listener residual.

### A2. Cada mudança aparece animada, na ordem [bloqueante]

1. Rodar a sequência canônica de 5 passos com ~2 s entre passos.
2. Não tocar no mouse/teclado durante a sequência.

Esperado:

- Cada passo é **visível acontecendo**: o clipe se move, o corte
  aparece, o efeito entra, o título surge, o volume muda — animado,
  não um salto seco de "antes/depois" sem transição perceptível
  (na velocidade padrão).
- O cursor fantasma (ou destaque equivalente) está no lugar da
  mudança **enquanto** ela acontece, não depois.
- A ordem visual é a ordem das chamadas; nenhum passo some, duplica
  ou aparece fora de ordem.
- O painel mostra o passo atual durante a execução e o próximo
  passo quando ele é conhecido; ao fim, mostra concluído/ocioso.
- A timeline rola/zooma para acompanhar quando o passo é fora da
  área visível — ou indica claramente onde foi, sem roubar o foco
  de forma a impedir o humano de voltar.
- Nenhum diálogo modal aparece por passo comum (confirmação só para
  destrutivo, como na Fase 2/3).

### A3. Humano edita junto, sem atropelo [bloqueante]

1. Iniciar a sequência canônica.
2. No meio (entre os passos 2 e 3), o humano: arrasta um clipe
   diferente, muda o playhead e dá play.
3. Deixar a sequência terminar.

Esperado:

- A edição manual funciona durante o trabalho do agente: arrastar,
  selecionar, play/pause e zoom respondem sem congelar a janela
  (sem travar > ~1 s perceptível por passo).
- A mudança do humano **não é desfeita nem sobrescrita** pelos
  passos seguintes do agente.
- Se um passo do agente foi planejado sobre uma revisão velha e
  conflita com a edição do humano, ele falha com
  `revision_conflict` (visível no painel/log) em vez de aplicar por
  cima; o agente relê e segue ou para com erro claro.
- Playhead/seleção do humano não são sequestrados a cada passo
  (no máximo, o destaque do agente é visual e temporário).

### A4. Pausar e retomar o agente [bloqueante]

1. Iniciar a sequência canônica.
2. Após o passo 2, pausar pelo controle da UI.
3. Esperar o cliente tentar o passo 3 (ou mandar o passo 3 na mão).
4. Retomar e deixar terminar.

Esperado:

- Pausado: nenhum passo novo é aplicado. A tentativa durante a
  pausa ou fica enfileirada de forma visível, ou é recusada com
  erro acionável ("pausado") — nunca aplicada em silêncio nem
  perdida sem registro.
- O estado "pausado" é óbvio na UI o tempo todo (não só no clique).
- Retomar continua de onde parou, sem reaplicar os passos 1–2.
- Pausar não desconecta o cliente nem perde a sessão; desconectar
  continua sendo uma ação separada e imediata.
- Editar manualmente durante a pausa funciona normalmente, e ao
  retomar vale a regra de revisão do cenário A3.

### A5. Velocidade da animação

1. Rodar a sequência em velocidade "tempo real" (padrão).
2. Repetir (projeto recarregado) em velocidade acelerada.
3. Repetir em "instantâneo".

Esperado:

- As três velocidades existem e a escolha persiste pelo menos
  durante a sessão (ideal: entre sessões, via setting).
- Acelerado: mesma sequência, visivelmente mais rápida, mesmos
  passos na mesma ordem, resultado final idêntico.
- Instantâneo: sem animação, mas o painel/trilha ainda registra
  cada passo; o resultado final é idêntico ao das outras
  velocidades. Instantâneo não pode virar "sem registro".
- Trocar a velocidade no meio da sequência não quebra, duplica nem
  pula passo; vale a partir do próximo passo.
- Valor inválido (se houver campo numérico) é limitado/recusado,
  nunca trava a animação para sempre nem divide por zero.

### A6. Desfazer qualquer passo [bloqueante]

1. Rodar a sequência canônica completa.
2. Ctrl+Z repetido até desfazer os 5 passos; conferir a timeline a
   cada undo.
3. Ctrl+Shift+Z (redo) até refazer os 5.
4. Repetir desfazendo um passo específico pela trilha/painel, se a
   UI oferecer desfazer por passo (não só o último).

Esperado:

- Cada passo do agente é **um** passo de undo nomeado na história
  (não cinco micro-passos por clipe, nem um macro único da
  sequência inteira), com nome legível do que foi feito.
- Undo/redo do humano e do agente dividem a mesma pilha (Fase 3):
  desfazer não corrompe seleção, playhead nem o estado do painel.
- Desfazer um passo do meio (se oferecido) ou é seguro e
  consistente, ou a UI explica por que só desfaz em ordem — nunca
  deixa a timeline num estado que nem o undo conserta.
- Depois de desfazer tudo, o projeto volta ao estado inicial
  (comparar com a cópia salva: mesmos clipes, posições, efeitos).
- O painel/trilha marca passos desfeitos como desfeitos, sem
  apagar o registro de que aconteceram.

### A7. Trilha/auditoria visual

1. Após A2–A6, abrir a trilha de passos da sessão.

Esperado:

- Cada passo aparece com: ordem, descrição legível, horário ou
  duração, resultado (aplicado/recusado/desfeito/falhou) e, quando
  falhou, o motivo (`revision_conflict`, `busy`, permissão etc.).
- A trilha bate com o log de auditoria do MCP (mesmos passos, mesma
  ordem) — a UI não inventa nem omite passo.
- Trilha longa (rodar 50+ passos pequenos) não trava a janela nem
  cresce sem limite de memória perceptível; rolar a lista é fluido.
- Fechar e reabrir o painel não apaga a trilha da sessão.

### A8. Falhas no meio do caminho

Executar cada sub-caso e conferir o "Esperado" comum abaixo:

1. Cliente desconecta (matar o bridge) no meio da sequência.
2. Cliente manda um passo inválido (id de clipe inexistente).
3. Cliente manda um passo destrutivo (ex.: fechar projeto com
   alterações não salvas) sem confirmação.
4. Dois clientes conectados mandam passos alternados.
5. Humano fecha o projeto / abre outro com o agente conectado.

Esperado (todos):

- A janela nunca trava nem crasha; o erro aparece no painel e para
  o cliente, com mensagem acionável.
- Passo inválido não aplica nada (nem parcialmente) e não entra na
  pilha de undo.
- Destrutivo pede confirmação ao humano (elicitation/`confirm_token`,
  Fase 2/3) com o modo agêntico aberto; recusar não aplica e o
  agente é avisado.
- Dois clientes: passos serializados, cada um atribuído ao seu
  cliente na trilha (cores/nomes distintos se houver), sem
  intercalar metade de um passo com metade de outro. (Vários
  agentes simultâneos plenos são Fase 20; aqui basta não corromper.)
- Trocar de projeto encerra ou reancora a sessão de forma explícita;
  passo planejado para o projeto antigo nunca cai no novo.
- Depois de cada falha, um passo válido seguinte funciona sem
  reiniciar a GUI.

### A9. Permissões e segurança não afrouxam

1. Repetir A2 com modo de permissão `read-only`.
2. Com `edit`, tentar pelo agente um caminho fora das allowed-roots.

Esperado:

- `read-only`: o agente conecta e lê, mas nenhum passo mutante é
  aplicado (nem `dry_run` vira aplicação); a recusa é visível.
- Fora das roots: recusado como no headless; o modo agêntico não é
  um atalho de permissão.
- O indicador de cliente conectado e o botão de desconectar estão
  visíveis o tempo todo em que houver agente conectado.

### A10. Desempenho e projeto grande

1. Abrir um projeto grande (milhares de clipes, ou o maior
   disponível) e rodar 20 passos espalhados pela timeline.

Esperado:

- Animação e edição manual continuam responsivas; nenhum passo
  congela a UI por mais de ~1 s além do custo da própria edição
  feita à mão.
- Notificações de mudança não inundam: rajada de passos gera
  atualização visual coalescida, não redesenho por micro-mudança
  (o debounce de `notifications` já é testado em
  `test_agentic.cpp`; aqui confere-se o efeito na tela).
- Memória não cresce passo a passo sem estabilizar (observar o
  monitor do sistema durante a sequência).

### A11. Acessibilidade e preferências do sistema

1. Ligar "reduzir movimento" do sistema operacional (se houver) e
   repetir A2.
2. Navegar pelos controles do modo agêntico só com teclado.

Esperado:

- Com reduzir-movimento, a animação é mínima/instantânea sem perder
  o registro dos passos.
- Pausar/retomar/desconectar são alcançáveis e operáveis por
  teclado, com foco visível.
- O estado do agente não é comunicado só por cor (texto/ícone junto).

## Contrato proposto (para a implementação e para os testes)

Nomes propostos — a implementação pode divergir, mas então
`tests/mcp/test_agentic.cpp` (bloco guardado no fim do arquivo) deve
ser adaptado no mesmo commit que pousar a API:

- `src/mcp/agentic.h`, namespace `Mcp`:
  - `enum class AgenticState { Idle, Working, Paused }`
  - `class AgenticSession` com `state()`, `pause()`, `resume()`,
    `setAnimationSpeed(double)` / `animationSpeed()` (0 = instantâneo,
    entrada fora da faixa é **limitada**, nunca guardada crua;
    teto `kMaxAnimationSpeed`), `currentStep()` / próximo passo
    legíveis para o painel, `history()` ordenado e limitado
    (`kMaxHistoryEntries`), e um ponto único de execução de passo
    que, pausado, recusa sem executar a mutação.
- Semânticas inegociáveis, qualquer que seja o nome final:
  1. Pausado ⇒ mutação não executa (força igual à do read-only
     testado hoje).
  2. Todo passo aplicado é um passo de undo nomeado, via
     `runMutation` — o modo agêntico anima e registra, não cria um
     caminho de mutação paralelo que pule permissão/revisão/auditoria.
  3. `expected_revision`, `busy` e `revision_conflict` continuam
     valendo com a janela aberta (testados hoje).
  4. Velocidade é só apresentação: o resultado da sequência é
     idêntico em qualquer velocidade.
  5. A trilha visual e o log de auditoria contam a mesma história.

## Mapa cenário → cobertura automatizada

| Cenário | Automatizado hoje (`test_agentic.cpp`) | Só manual |
|---|---|---|
| A1 abrir/desligar | `app_status` mode/clients | UI, indicador, sem listener |
| A2 animado na ordem | `mutationInProgress`, dry_run | animação, cursor, painel |
| A3 humano junto | `revision_conflict` bloqueia | responsividade, foco |
| A4 pausar/retomar | read-only bloqueia (piso) | pausa de verdade, fila/recusa |
| A5 velocidade | — (bloco guardado) | três velocidades, troca no meio |
| A6 desfazer passo | gates do `runUndoStep` | pilha real, nomes, redo |
| A7 trilha | — (bloco guardado: ordem/limite) | UI da trilha × auditoria |
| A8 falhas | `busy`, conflito, erro limpo | desconexão, 2 clientes, troca de projeto |
| A9 permissões | read-only, dry_run recusado | roots na GUI, indicador |
| A10 desempenho | coalescência de notificações | projeto grande, memória |
| A11 acessibilidade | — | reduzir movimento, teclado |

## Fora de escopo deste aceite

- Vários agentes editando ao mesmo tempo em tracks/sequências
  diferentes com cores próprias e undo por autor: é a Fase 20.
  Aqui, dois clientes só precisam não corromper (A8.4).
- Scripts Python no editor (Fase 18), modelos de IA (Fases 14–15),
  stock (Fase 17): o modo agêntico só precisa mostrar os passos que
  essas fases gerarem via MCP, como qualquer outro passo.
- Qualidade/beleza da animação além de "visível, ordenada, sem
  travar": julgamento do Pato na gravação, não critério binário.

## Registro do aceite

| Campo | Valor |
|---|---|
| Data | |
| Quem executou | |
| Binário/commit | |
| SO | |
| Projeto de teste | |
| Gravação (link/arquivo) | |
| A1–A11 | Passou/Falhou/Bloqueado por cenário |
| Falhas abertas (links) | |
| Veredito | Aceito / Aceito com ressalvas / Não aceito |

Aceite da Fase 19 (PLAN.md) = A1–A4, A6 e A8–A9 passando, nenhum
bloqueante aberto, e a gravação mostrando a sequência canônica
animada com o humano editando junto sem travar.
