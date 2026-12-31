<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Conflitos humano × agente (Fase 19)

Como o modo agêntico ao vivo impede o agente de **sobrescrever a edição
do humano** quando os dois mexem no mesmo projeto com a janela aberta.
Código: `src/mcp/agenticconflict.h/.cpp` (namespace
`Mcp::AgenticConflict`). Este documento é o desenho + o roteiro de
integração; o módulo ainda **não está ligado** em `transaction.cpp` /
`ids.cpp` (posse de outros agentes), então hoje ele não muda
comportamento nenhum — ver "Integração" no fim.

## O buraco que existia

A revisão do documento (`ids.h currentRevision()`) é um contador global
sem autor, e `expected_revision` é **opcional** nas mutações
(`transaction.h`). Cenário que perdia trabalho:

1. Agente lê a timeline na revisão 40 e vai pensar/animar o passo.
2. Humano, com a janela aberta, corta um clipe → revisão 41.
3. Agente escreve **sem** `expected_revision` → passa direto e aplica
   por cima do corte do humano. Último a escrever vence, em silêncio.

E mesmo com `expected_revision`, o erro antigo não dizia **quem**
mexeu (humano? outro agente? o próprio agente? undo? troca de
documento? mint de id?) — e ainda ensinava a saída errada: *"retry with
expected_revision %2 **or omit it**"* (`transaction.cpp`,
`ids.cpp checkExpectedRevision`). Omitir é exatamente o bypass que
sobrescreve. As duas frases precisam sair na integração.

## Modelo

### Jornal de revisões com autor

Cada bump de revisão vira um evento num anel limitado (512):

```json
{"revision": 41, "author": "human", "label": "Cut clip",
 "scopes": ["clip:9f2…"], "at_ms": 1767052800000}
```

- `author`: `human` (edição/undo/redo na GUI), `agent` (mutação MCP,
  com `actor_id` de qual cliente/agente), `system` (troca de
  documento, mint/healing de id) ou `unknown` (bump sem atribuição).
- `scopes`: ids do que foi tocado (`clip:<uuid>`, `track:<uuid>`,
  `sequence:<uuid>`, `bin`, `timeline`). Vazio = escopo desconhecido,
  e desconhecido **sobrepõe tudo** (fail closed).
- Revisão que caiu do anel, ou bump que ninguém registrou, conta como
  **unknown** na avaliação — nunca como "provavelmente foi o agente".
- Registrar a mesma revisão duas vezes funde os eventos (uma macro
  pode bumpar várias vezes): escopos unem, `unknown` é promovido,
  `human` nunca é rebaixado.

### Baseline do ator

`noteActorSeen(actorId, revision)` guarda a revisão mais nova que cada
agente comprovadamente viu (após leituras e após as próprias
mutações; só anda pra frente). Isso permite bloquear mesmo quando o
agente **omite** `expected_revision`: se a baseline dele é 40, a atual
é 41 e o 41 foi humano, há prova de intervenção — bloqueia igual.

### O portão: `assess()`

Avaliação pura (não muta documento, jornal nem baselines), rodada
antes de qualquer escrita. Vereditos:

| Situação | Veredito | `code` |
|---|---|---|
| `expected_revision` == atual | passa, sem aviso | `clear` |
| Baseline velha, mas tudo que interveio é comprovadamente do **próprio ator** ou bookkeeping `system` (mint de id) | passa **com aviso** | `revision_advanced_by_self` |
| Baseline velha e interveio **humano**, outro agente, bump desconhecido/não registrado ou troca de documento | **bloqueia, não muta nada** | `revision_conflict` (+ `conflict_kind`: `human`/`agent`/`unknown`) |
| Sem `expected_revision`, sem baseline conhecida, humano presente ou editou há pouco (janela de 30 s) | **bloqueia** | `missing_expected_revision` |
| Sem `expected_revision`, mas baseline conhecida == atual | passa com aviso | `unprotected_write` |
| Sem `expected_revision`, sem baseline, nenhum humano ativo | passa com aviso (política default) | `unprotected_write` |
| `expected_revision` malformado (fracionário, negativo, string, > 2⁵³) | **bloqueia** | `invalid_expected_revision` |
| `expected_revision` maior que a atual (outro documento/sessão velha) | **bloqueia** | `expected_revision_in_future` |

Regras duras, sem exceção nem flag de força:

- **Nunca sobrescrever**: bloqueio = zero mutação, e o erro diz isso
  (`mutated:false`, `overwrite_prevented:true` quando foi edição
  humana protegida). Não existe `force:true`.
- A única saída de um conflito é reler, mostrar pro humano o que
  mudou, replanejar e repetir com `expected_revision` = revisão atual.
  A mensagem de erro e o `next_action` dizem isso e proíbem
  explicitamente omitir o campo ou repetir às cegas.
- Malformado não é "ausente": o portão antigo tratava qualquer coisa
  que não fosse o número exato do mesmo jeito; aqui bug de cliente
  bloqueia com código próprio em vez de virar escrita desprotegida.

Exemplo de erro estruturado (o `code:"revision_conflict"` é o mesmo de
hoje, pra cliente que já ramifica nele continuar funcionando):

```json
{"code": "revision_conflict", "conflict_kind": "human",
 "verdict": "conflict", "may_proceed": false, "retryable": true,
 "expected_revision": 40, "current_revision": 41,
 "human_intervened": true, "overwrite_prevented": true,
 "mutated": false,
 "intervening": [{"revision": 41, "author": "human", "label": "Cut clip"}],
 "intervening_total": 1,
 "next_action": "re-read state, re-plan, retry with expected_revision=current_revision; never omit expected_revision to bypass"}
```

### Políticas (só afetam `expected_revision` ausente)

Presente-e-velho bloqueia em qualquer política.

- `require-when-human-active` (**default**, o modo ao vivo): ausente
  sem baseline provada bloqueia se humano presente/recente; senão
  passa com aviso `unprotected_write`.
- `always-require`: ausente sempre bloqueia. Estado final da Fase 19,
  quando os clientes ecoarem revisão sempre.
- `legacy-optional`: ausente passa com aviso (nunca em silêncio).
  Só pra headless de ator único; errado com janela aberta. Mesmo nela,
  baseline conhecida + intervenção humana **bloqueia** — a política
  perdoa falta de prova, não prova de conflito.

`setPolicy()` / `policyFromName()`; sugestão de fiação:
`MCPLIVE_MCP_CONFLICT_POLICY` ou KConfig ao lado de `mcpPermissionMode`,
com valor inválido caindo pra `require-when-human-active` + warning
(fail closed, como `MCPLIVE_MCP_PERMISSIONS`).

### Aviso (nunca silencioso)

Passar com aviso ou bloquear gera aviso pros **dois** lados:

- **Pro agente**: o payload vai no resultado estruturado da tool
  (`warning`, `code`, revisões, intervenientes) — inclusive no
  sucesso, pra ele saber que escreveu desprotegido ou sobre a própria
  revisão.
- **Pro humano**: `emitWarning(assessment, tool)` chama o handler
  registrado pelo host (toast/banner na janela do modo agêntico, ou
  notificação MCP), loga via `qWarning` e guarda num anel de avisos
  recentes (32) exposto em `statusJson()` pro `app_status` e pro
  banner. Bloqueio tem `severity:"blocked"`, aviso que passou tem
  `severity:"warning"`.

Texto pro humano deve ser curto e nomear o que foi protegido, ex.:
*"O agente tentou aplicar um passo baseado numa versão antiga do
projeto. Sua edição foi mantida e nada foi sobrescrito."* — o detalhe
técnico fica no payload.

### Passo animado/pausado: re-checar antes de aplicar

No modo agêntico o passo é planejado, animado e às vezes espera
aprovação ou pausa — janela perfeita pro humano editar no meio.
`beginStep(tool, actor, scopes)` captura a revisão-base no
planejamento; `recheckStep(step)` roda o `assess()` de novo **imediatamente
antes de aplicar**, com a base como `expected_revision`. Se o humano
editou durante a animação/pausa, o passo para, avisa e é replanejado
contra o estado novo — nunca aplicado por cima. Isso também fecha a
corrida entre o portão inicial e a aplicação quando a mutação bombeia
o event loop (o caso `busy`/reentrância de `transaction.h`).

### Escopos disjuntos (opt-in, desligado)

`CheckRequest.allowDisjointScopes` permite passar com aviso quando a
baseline está velha mas **todos** os eventos intervenientes têm escopo
conhecido e disjunto do que a escrita toca (ex.: humano mexeu na
track de áudio, agente escreve numa sequência diferente). Default é
`false` e deve continuar assim até a captura de escopo das edições da
GUI ser completa: hoje edição humana tende a vir sem escopo, e escopo
vazio sobrepõe tudo, então ligar cedo demais reabriria o buraco.
Sobreposição: match exato, `*`, vazio de qualquer lado, ou
ancestral/descendente com `/` (`sequence:<uuid>` ×
`sequence:<uuid>/track:<uuid>`).

## Integração (roteiro pro integrador)

Arquivos fora da posse deste agente; nenhum passo é opcional pro
aceite, mas a ordem mantém o comportamento atual até o passo 3.

1. **Build**: adicionar `mcp/agenticconflict.cpp` em
   `src/mcp/CMakeLists.txt`.
2. **Atribuição**: em `ids.cpp bumpRevision()`, após o bump, chamar
   `AgenticConflict::recordRevision(currentAuthor(), currentActorId(), label)`
   (label = texto do undo quando houver). Em `transaction.cpp
   runMutation`/`runUndoStep`, envolver a execução em
   `AgenticConflict::ScopedAuthor(Author::Agent, actorId)`. No host
   GUI: `setDefaultAuthor(Author::Human)` (edição fora de escopo de
   agente é humana) e `setHumanPresent(true)` enquanto o modo
   agêntico estiver ligado; headless mantém default `unknown`.
   Troca de documento chama `noteDocumentSwitch()`.
3. **Portão**: em `transaction.cpp`, trocar `checkRevisionGate` por
   `assessArgs(name, args, actorId, scopes)` + `emitWarning(...)`;
   bloqueou → `auditLog` + `assessment.toError()`; passou com aviso →
   fundir `assessment.toJson()` no resultado estruturado. Remover o
   *"or omit it"* de `transaction.cpp` e de `ids.cpp
   checkExpectedRevision` (ou aposentar este último em favor do
   `assess`).
4. **Actor id**: hoje não há identidade de cliente threaded até
   `runMutation`. Usar o id de conexão que `notifications.h` já
   conhece (ou o da sessão) — **nunca** um placeholder compartilhado
   tipo `"mcp-client"`: dois agentes com o mesmo id pareceriam "o
   próprio ator" e um passaria por cima do outro com aviso. Sem id
   real ainda, passar vazio: intervenção de agente vira
   `other_agent` e bloqueia (seguro, só mais conservador).
5. **Baselines**: `noteActorSeen` após tools de leitura e após
   mutação bem-sucedida (o resultado já carrega a revisão nova).
6. **Superfície**: `statusJson()` fundido no `app_status`;
   `setWarningHandler` ligado ao toast/banner do modo agêntico;
   passos animados usam `beginStep`/`recheckStep`.
7. **Escopos**: preencher `scopes` das escritas a partir dos ids que a
   tool já resolve; escopo de edição humana vem depois (undo label +
   entidades tocadas) e só então avaliar `allowDisjointScopes`.

## Testes sugeridos (arquivo de teste é de outro agente)

- Humano intervém + `expected_revision` velho → bloqueia,
  `conflict_kind:"human"`, documento intacto.
- Humano intervém + campo omitido + baseline conhecida → bloqueia.
- Humano presente + omitido + sem baseline → `missing_expected_revision`.
- Só o próprio agente interveio → passa com `revision_advanced_by_self`.
- Bump não registrado entre baseline e atual → bloqueia como `unknown`.
- Malformado (1.5, -1, `"41"`) → `invalid_expected_revision`; futuro →
  `expected_revision_in_future`.
- `beginStep`, humano edita, `recheckStep` → bloqueia.
- Aviso emitido nos dois caminhos (passou com aviso e bloqueado) e
  presente em `statusJson().recent_warnings`.
- Troca de documento invalida baseline antiga.

## Limites honestos

- Não é merge/OT/CRDT: conflito **para** e pede replanejamento; não
  tenta fundir edição humana e do agente automaticamente.
- Jornal e baselines são em memória da sessão; reiniciar o editor
  zera os dois (baseline desconhecida + humano presente = bloqueia e
  pede releitura, que é o comportamento seguro).
- A revisão continua global: sem escopos completos, qualquer edição
  humana bloqueia qualquer escrita velha do agente, mesmo em outra
  sequência. Conservador de propósito até o passo 7 da integração.
- Undo do humano sobre passo do agente (e vice-versa) é edição humana
  comum pro jornal: bloqueia escrita velha igual. Undo **por autor**
  é outro item da Fase 19/20, não este módulo.

## Aceite

Com a janela aberta em modo agêntico: agente lê, humano corta um
clipe, agente tenta escrever com baseline velha **e** sem
`expected_revision` — nas duas tentativas nada é sobrescrito, o humano
vê o aviso na janela, o agente recebe `revision_conflict`/
`missing_expected_revision` com quem mexeu e o que fazer, relê,
replaneja e só então aplica com a revisão atual.
