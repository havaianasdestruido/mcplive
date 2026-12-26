<!--
    SPDX-FileCopyrightText: 2026 The mcplive contributors
    SPDX-License-Identifier: CC0-1.0
-->

# Spike — IDs estáveis (`kdenlive:mcp_id`)

Fase 0, agente A5. Base: `master` @ `1814c8f`. Método: leitura de código
(não há Qt 6.10/KF6/MLT nesta máquina, nada aqui foi compilado contra o app;
o `IdRegistry` foi validado isolado, ver REPORT.md). Referências `file:line`
são da base acima.

## Veredito

**Viável, com um desenho específico — não é "gravar a propriedade e pronto".**
A propriedade sobrevive ao round-trip salvar/abrir **se** ela morar no objeto
MLT certo e **se** os caminhos que recriam esse objeto a carregarem
explicitamente. Há três fatos que moldam o desenho:

1. **Salvar é serializar o MLT vivo.** `ProjectItemModel::sceneList`
   (`src/bin/projectitemmodel.cpp:1756`) roda o consumer XML do MLT com
   `store=kdenlive` (`:1782`) sobre o tractor do projeto. Qualquer
   propriedade `kdenlive:*` presente num objeto alcançável (producer/entry,
   tractor de track, transition, filter) vai para o arquivo; o MLT ignora
   propriedades desconhecidas ao renderizar e o upstream as preserva ao
   salvar de novo (é o mecanismo de todas as `kdenlive:*`, ver
   `dev-docs/fileformat.md`). Propriedades com prefixo `_` **não** são
   serializadas: `_kdenlive_cid` é gravado no producer do clip
   (`src/timeline2/model/clipmodel.cpp:43`) e não aparece em nenhum
   `tests/dataset/*.kdenlive`, enquanto `kdenlive:id`, gravado no mesmo
   lugar, aparece como propriedade da `<entry>`. Logo o nome tem que ser
   `kdenlive:mcp_id`, nunca `_kdenlive_mcp_id`.
2. **Carregar recria quase tudo.** O `meltBuilder` não reaproveita os objetos
   do arquivo: ele constrói modelos novos e, em vários caminhos, producers/
   transitions/filters novos, copiando só uma whitelist de propriedades.
   Sem carry explícito, o `mcp_id` morre na carga mesmo tendo sido salvo.
3. **Os ids de sessão não são um namespace só** (ver §2). Um registry único
   `int -> uuid` colide clip com efeito. O contrato da Fase 0 fica, mas com
   **uma instância de `IdRegistry` por namespace**.

## 1. Onde cada entidade guarda o `mcp_id`

| Entidade | Objeto MLT dono da propriedade | Por quê esse objeto |
|---|---|---|
| Clip na timeline | producer **cut** do `ClipModel` (`m_producer`), nunca `m_producer->parent()` | O parent é o master/clone compartilhado por track/estado (`ProjectClip::getTimelineProducer`, `src/bin/projectclip.cpp:965`): vários clips dividem o mesmo parent, e `cloneProducer` (`:1440`) é round-trip XML do master que copia **todas** as propriedades. `mcp_id` no parent vazaria para todo clip do mesmo bin/track. No cut, ele serializa como propriedade da `<entry>` — exatamente como `kdenlive:id` hoje (`clipmodel.cpp:42`, dataset `av.kdenlive` entry com `kdenlive:id`). |
| Track | tractor da track (`TrackModel::m_track`) | É onde já moram `kdenlive:track_name`, `kdenlive:trackheight`, `kdenlive:audio_track` (`src/timeline2/model/trackmodel.cpp:36-52`). |
| Composição | transition da `CompositionModel` | Mesmo objeto que carrega `kdenlive_id` (tipo) e parâmetros. |
| Mix (same-track) | transition do mix (`m_sameCompositions[secondClipId]`) | Mix não tem id de sessão próprio: é chaveado pelo id do segundo clip (`trackmodel.cpp:2485`, `ObjectId(TimelineMix, secondClipId, ...)`). A propriedade na transition é a única identidade dele. |
| Efeito (instância) | filter MLT do `EffectItemModel` | Mesmo objeto que carrega `kdenlive_id` (`src/effects/effectstack/model/effectitemmodel.cpp:46`). Vale para stack de clip, track e master. |
| Grupo | nó do grupo no JSON de grupos da sequência (campo novo `mcp_id`) | Grupo não tem objeto MLT. O JSON (`GroupsModel::toJson`, `src/timeline2/model/groupsmodel.cpp:773`) hoje só tem `type`/`children`/`data` posicional; campo extra é ignorado por `fromJson` (`:832`) e pelo upstream. |
| Pasta do bin | propriedade nova no `main_bin`: `kdenlive:foldermcp.<folderId>` | Pasta é só a propriedade `kdenlive:folder.<pai>.<id>` = nome (`src/bin/binplaylist.cpp:34`). Não há objeto por pasta; uma propriedade irmã no mesmo playlist é o menor encaixe. (Prioridade baixa: pasta pode estrear com id volátil.) |
| Clip do bin / sequência | já resolvido: `kdenlive:control_uuid` / `kdenlive:uuid` | Não cunhar nada. |

## 2. Namespaces de id de sessão (achado crítico)

- **Timeline:** clips, tracks, composições, grupos, marcadores e legendas
  compartilham `KdenliveDoc::next_id` (`src/doc/kdenlivedoc.cpp:74`,
  resetado em todo construtor de documento, `:89/:130/:149`;
  `TimelineModel::getNextId`, `src/timeline2/model/timelinemodel.cpp:5699`).
  Único dentro do documento, reusado entre documentos → registry por
  documento, `clear()` ao fechar.
- **Árvore:** bin items e effect items compartilham
  `AbstractTreeModel::currentTreeId` (`src/abstractmodel/abstracttreemodel.cpp:16`,
  **nunca resetado**). Colide com o namespace da timeline.
- **Mix:** sem id; chave = id do segundo clip. Colide com o clip.
- **Bin:** `clipId` é string numérica de outro contador
  (`ProjectItemModel::m_nextId`, `src/bin/projectitemmodel.cpp:57`); para
  MCP usa-se `control_uuid`, fora do registry.

Consequência: **três instâncias** de `IdRegistry` por documento
(timeline / árvore-efeitos / mixes), ou evoluir o contrato na Fase 2 para
chave `(kind, sessionId)`. O header do registry documenta isso. Sem essa
separação, `idForSessionId(42)` devolveria o mesmo UUID para um clip e um
efeito — erro silencioso exatamente do tipo que o PLAN quer evitar.

## 3. Nascimento e morte (onde registrar/desregistrar)

Registro no modelo já é centralizado; o registry MCP espelha esses pontos:

| Entidade | Nasce | Morre |
|---|---|---|
| Clip | `ClipModel::construct` (2 overloads, `clipmodel.cpp:76` criação, `:109` carga) → `TimelineModel::registerClip` (`timelinemodel.cpp:5496`) | `deregisterClip_lambda` (`:5540`), via `requestItemDeletion` (`:2628`) |
| Track | `TrackModel::construct` (`trackmodel.cpp:123`) → `registerTrack` (`timelinemodel.cpp:5457`) | `deregisterTrack_lambda` (`:5512`) |
| Composição | `CompositionModel::construct` (`compositionmodel.cpp:25`) → `registerComposition` (`timelinemodel.cpp:6045`) | `deregisterComposition_lambda` (`:6114`) |
| Grupo | `GroupsModel::groupItems` (`groupsmodel.cpp:98`, gid novo) e `fromJson` (`:832`, via `groupItems`) | `destructGroupItem_lambda` / `deregisterGroup` (`timelinemodel.cpp:5559`) |
| Efeito | `EffectItemModel::construct` (2 overloads, `effectitemmodel.cpp:41` novo, `:57` existente) via `doAppendEffect`/`copyEffectWithUndo`/`importEffects` | `removeEffectWithUndo` (`effectstackmodel.cpp:222`), `removeItem_lambda` |
| Mix | `TrackModel::createMix` (3 overloads, `trackmodel.cpp:2385/:2439/:2491`) | remoção do mix / deleção de um dos clips (`m_sameCompositions`/`m_mixList`) |

Undo/redo: os lambdas de deregister capturam o `shared_ptr` do modelo
(ex.: `timelinemodel.cpp:6097`), então desfazer re-registra **o mesmo objeto
MLT com o mesmo `mcp_id`** — identidade restaurada de graça, desde que o
registry não seja limpo no deregister de forma destrutiva para o undo.
Regra prática: `forget()` só em deleção definitiva fora de undo, ou nem
isso — mapping órfão é inofensivo se o session id nunca for reusado dentro
do documento (não é: `next_id` só cresce). A exceção é fechar o documento
(`clear()` obrigatório, §2).

## 4. Save/load: a propriedade sobrevive?

**Save: sim**, pelo §1 (consumer XML sobre o MLT vivo). Nenhum código novo
de serialização.

**Load: só com carry explícito**, porque a carga recria objetos:

- **Clip:** `constructTrackFromMelt` (`src/timeline2/model/builders/meltBuilder.cpp:767`)
  pega o producer da entry e chama `ClipModel::construct(timeline, binId,
  clip, ...)` (`:992` e variantes), que chama
  `giveMasterAndGetTimelineProducer` (`clipmodel.cpp:124`). Essa função
  (`src/bin/projectclip.cpp:1209`) em vários caminhos **descarta** o producer
  carregado e devolve um cut novo do master/clone (master já carregado,
  `:1242`; disabled, `:1250/:1326`; track producer incorreto, `:1291/:1309`;
  placeholder, `:1342`). Só `kdenlive:audio_index` é carregado à mão num
  desses caminhos (`:1255`) — é o padrão a seguir: ler `kdenlive:mcp_id` do
  producer da entry **antes** e reaplicar no producer resultante, num único
  ponto em `ClipModel::construct` (overload de carga). Efeitos do clip são
  importados do producer original (`clipmodel.cpp:140`), então o carry de
  efeito é separado (abaixo).
- **Track:** na carga a track é criada nova (`requestTrackInsertion` →
  `TrackModel` com tractor novo) e só uma whitelist é copiada do tractor do
  arquivo via `setTrackProperty` (`meltBuilder.cpp:677-691`:
  trackheight/collapsed/track_name/audio_track/hide). Adicionar
  `kdenlive:mcp_id` a essa cópia (1 linha + leitura).
- **Composição:** a transition do arquivo **não** é reaproveitada:
  `requestCompositionInsertion` (`meltBuilder.cpp:328/:587`) →
  `CompositionModel::construct` cria transition nova e de
  `sourceProperties` só copia parâmetros definidos no XML do asset +
  `force_track` (`compositionmodel.cpp:25-52`). Carry: copiar
  `kdenlive:mcp_id` de `sourceProperties` — mas só na carga, não no paste
  (paste usa o mesmo caminho, `timelinefunctions.cpp:1187`). Distinguir por
  flag nova no construct ou aplicar o bind fora dele, no meltBuilder, depois
  da inserção (preferido: não muda assinatura usada pelo paste).
- **Mix:** na carga a transition do arquivo **é** reaproveitada
  (`plantMix` → `loadMix`, `timelinemodel.cpp:7836`, `trackmodel.cpp:2773`).
  Propriedade sobrevive sozinha; só bind no registry.
- **Efeito:** dois caminhos em `importEffects`
  (`effectstackmodel.cpp:1499`): `alreadyExist=true` usa o filter carregado
  direto (`:1554`) — sobrevive; `alreadyExist=false` cria asset novo e faz
  `asset->inherit(*filter)` (`:1560`), que copia **todas** as propriedades,
  inclusive um eventual `mcp_id` — esse caminho é duplicação (master stack
  `timelinemodel.cpp:6933`, track/clip com `alreadyExist=false` default no
  header `effectstackmodel.hpp:57`), então aqui o certo é **limpar**
  `kdenlive:mcp_id` após o inherit e cunhar novo. Atenção: quem chama com
  qual valor decide identidade; auditar chamadores na Fase 2
  (`clipmodel.cpp:140` passa `result.second`; `trackmodel.cpp:1712` usa o
  default `false` — efeito de track na carga duplicaria identidade se não
  limpar, ou perde se limpar: decidir com teste).
- **Grupo:** `fromJson` recria grupos por posição (`groupsmodel.cpp:832`,
  folha = `track:pos:subLayer`). Ler o campo `mcp_id` do nó e bindar ao gid
  novo devolvido por `groupItems`. Sem campo (projeto antigo/upstream),
  cunha na primeira exposição MCP (§6).

## 5. Cópias: cut/clone/paste geram ID novo onde?

Boa notícia: quase todo caminho de cópia **cria entidade nova pelo
construct**, então cunhar no construct dá ID novo de graça — desde que
ninguém copie a propriedade junto:

| Operação | Caminho | ID novo? |
|---|---|---|
| Split/cut | `processClipCut` (`timelinefunctions.cpp:151`) = `cloneClip` (`:211`) + resize do original | Sim: esquerda mantém (mesmo objeto), direita nasce no clone. Exatamente a semântica do PLAN §5.1. |
| Clone de clip | `cloneClip` (`:81`) → `requestClipCreation` + `passTimelineProperties` (`clipmodel.cpp:1349`, whitelist `hide_keyframes,activeeffect`) + `importEffects(sourceStack)` | Sim, se `mcp_id` não entrar na whitelist. Efeitos clonados via `copyEffectWithUndo` (`effectstackmodel.cpp:598`) constroem filter novo e copiam só parâmetros + `kfrhidden/collapsed/builtin` — ID novo de graça. |
| Copy/paste timeline | `copyClips` serializa via `ClipModel::toXml` (`clipmodel.cpp:1385`, atributos próprios, sem propriedades do producer) e efeitos via `toXml` da stack (whitelist `disable/collapsed/builtin` + parâmetros, `effectstackmodel.cpp:373`); paste recria via `requestClipCreation` (`timelinefunctions.cpp:2695`) | Sim. Nada no XML da área de transferência carrega `mcp_id` — nem deve. |
| Paste de efeito (XML) | `fromXml`/`fromMltXml` (`effectstackmodel.cpp:389/:415`) | `fromXml`: sim (whitelist). **`fromMltXml`: não** — passa *todas* as propriedades como params (`:405`) e `doAppendEffect` as grava no filter novo. Usado na carga de efeitos do bin (`src/mltcontroller/clipcontroller.cpp:137`); se um dia servir a paste, filtrar `kdenlive:mcp_id` dos params. |
| Duplicar clip do bin | `bin.cpp:3186` remove `control_uuid` do XML e recria | Bin usa `control_uuid`; efeitos duplicados via `importEffects(stack)` (`bin.cpp:3104`) = cópia, ID novo. |
| Duplicar sequência | `bin.cpp:3139-3175`: clone XML da sequência inteira, limpa só `control_uuid` | **Não**: todos os `mcp_id` internos (clips/tracks/efeitos/grupos) são copiados verbatim. Exige strip de `kdenlive:mcp_id` no XML duplicado **ou** dedupe no bind (§7). Idem importar projeto/sequência de outro arquivo. |
| Troca de producer do clip (velocidade, estado, reload) | `refreshProducerFromBin` (`clipmodel.cpp:868`) substitui `m_producer` e regrava `kdenlive:id`/`_kdenlive_cid` (`:974-975`) | Mesma entidade: **carregar** o `mcp_id` do producer velho para o novo, junto dessas duas linhas. Sem isso, mudar velocidade apaga a identidade. |
| Proxy/reload do bin, thumb, disabled | `cloneProducer`/`softClone` com `pass_list` seletivo (`ClipController::getPassPropertiesList`, `clipcontroller.cpp:445`; `playlistclip.cpp:207`; `sequenceclip.cpp:180`) | Irrelevante se `mcp_id` nunca estiver no master/parent (§1). **Não** adicionar `kdenlive:mcp_id` a nenhum `pass_list`. |

## 6. Menor conjunto de pontos de cunhagem/carry (Fase 2)

Cunhar (entidade nova, sempre que o objeto MLT nasce sem `mcp_id`):

1. `ClipModel` ctor (`clipmodel.cpp:42`, ao lado de `kdenlive:id`): se o cut
   não tem `kdenlive:mcp_id`, cunha. Cobre criação, clone, cut, paste.
2. `TrackModel` ctor novo (`trackmodel.cpp:25`): cunha no tractor.
3. `CompositionModel::construct` (`compositionmodel.cpp:25`): cunha na
   transition nova.
4. `TrackModel::createMix` — 3 overloads; centralizar num helper ou cunhar
   nos três (são 3 linhas).
5. `EffectItemModel::construct(effectId, ...)` (`effectitemmodel.cpp:41`,
   ao lado de `kdenlive_id`): cunha no filter. O overload de filter
   existente (`:57`) **não** cunha se já houver; cunha se faltar (backfill).
6. Grupo: cunhar no `groupItems` e gravar no nó em `toJson`; ou cunhar
   preguiçosamente na exposição MCP e injetar no JSON no `storeGroups`.
   Preguiçoso é menos invasivo (grupo é o caso mais fraco).

Carregar/bindar (carga e recriação):

7. Clip: carry entry→producer novo em `ClipModel::construct` (carga) +
   `refreshProducerFromBin`.
8. Track: whitelist do `meltBuilder.cpp:677-691` ganha `kdenlive:mcp_id`.
9. Composição: bind pós-inserção no meltBuilder (não no construct, §4).
10. Mix/efeito `alreadyExist`: só bind. Efeito `inherit`: limpar + cunhar.
11. Grupo: `fromJson` lê `mcp_id` do nó e binda.
12. Dedupe no bind (§7) como rede de segurança para duplicar sequência e
    importar projeto.

Isso é tudo: ~12 pontos, nenhum deles em caminho quente de render, nenhum
exige mudar formato além de propriedades novas ignoráveis.

## 7. Duplicados e `stale_id`

`mcp_id` duplicado acontece de verdade: duplicar sequência (§5), copiar o
arquivo do projeto, importar sequência de outro projeto, merge manual de
XML. Regra: **primeiro bind vence**; ao encontrar UUID já bound a outro
session id, cunha um novo para a segunda entidade, **reescreve a
propriedade no objeto MLT dela** e segue (log em stderr/auditoria). O
`IdRegistry::bind` em si é "último vence" (contrato simples); a política de
dedupe é do chamador, que consulta `sessionIdFor()` antes — documentado no
header. UUID desconhecido em tool = `stale_id` (registry devolve
`nullopt`), distinto de entidade inexistente.

## 8. Backfill marca o documento como modificado? (PLAN §13.5)

**Recomendação: não — backfill preguiçoso na exposição MCP, sem marcar
modified.**

Precedente contrário existe e é forte: o backfill de `control_uuid` no
`DocumentChecker` (`src/doc/documentchecker.cpp:376-472`) grava no XML e
marca `modified=1` no documento, o que vira `setModified(true)` + backup na
abertura (`src/doc/kdenlivedoc.cpp:319-327`). Para `control_uuid` isso é
certo: é identidade de correção do bin, sem ela o projeto está quebrado.

Para `mcp_id` é diferente:

- Marcar modified faria **todo** projeto aberto no mcplive (mesmo sem usar
  MCP, mesmo só para assistir/renderizar) nascer modificado, com backup e
  prompt de salvar ao fechar. É o tipo de atrito que faz o fork parecer
  hostil e quebra a expectativa "abri no upstream, abri aqui, nada mudou".
- O custo de não marcar é pequeno e declarável: IDs cunhados em memória só
  persistem no próximo save (de quem quer que seja). Se fechar sem salvar,
  a próxima abertura cunha outros — o agente deve tratar UUID de projeto
  nunca salvo como efêmero. Mitigações: `app_status`/`timeline_get`
  expõem `ids_persisted: false` enquanto houver backfill não salvo;
  qualquer mutação MCP já marca modified via undo stack
  (`kdenlivedoc.cpp:1187`, `setModified(!isClean())`), então numa sessão de
  edição de verdade os IDs persistem junto no primeiro save; headless, o
  agente controla o save.
- Backfill **preguiçoso** (cunhar quando a entidade é exposta via MCP, não
  na carga do documento) reforça isso: quem nunca usa MCP nunca ganha
  propriedade nova no arquivo, e o diff de um save no mcplive vs. upstream
  continua zero para esse usuário. Entidades **novas** cunham no construct
  (§6) independentemente — criação já marca modified, custo zero.

Se um dia o upstream adotar a propriedade, aí sim backfill eager + modified
vira conversa de migração de formato. Para o fork, não.

## 9. Plano de teste round-trip + upstream (Fase 2, quando houver build)

1. **Unitário (Catch2, padrão da casa):** registry (mint/bind/forget/
   duplicado/normalização — já validado isolado nesta fase); cunhagem por
   entidade; carry em `refreshProducerFromBin` (mudar velocidade mantém
   UUID); cut mantém esquerda/cunha direita; clone/paste cunham; duplicar
   sequência dedupe.
2. **Round-trip de arquivo:** projeto fixture com 2 sequências, tracks
   A/V, clip com efeito+keyframe, composição, mix, grupo, título, legenda →
   abrir headless, listar IDs via MCP, salvar, fechar, reabrir, listar de
   novo → conjuntos iguais por entidade (comparar por âncora humana:
   sequência/track/posição/bin `control_uuid`). Repetir salvando pela GUI.
3. **Upstream:** abrir o arquivo salvo no Kdenlive upstream da mesma versão
   (sem erro, sem prompt de reparo), salvar lá, reabrir no mcplive → IDs
   intactos. Renderizar com `melt arquivo.kdenlive` e conferir saída
   idêntica à de antes da cunhagem (propriedade ignorada no render).
4. **Projeto antigo:** fixture sem nenhum `mcp_id` (dataset atual serve) →
   abre sem marcar modified, IDs cunhados na exposição, save persiste,
   reabertura mantém.
5. **Duplicados:** duplicar sequência e importar a mesma sequência duas
   vezes → nenhum UUID repetido vivo; segunda cópia com IDs novos.
6. **Undo:** deletar clip/efeito/track, desfazer → mesmo UUID; refazer e
   desfazer de novo → idem. Fechar documento e abrir outro → registry
   limpo, nenhum vazamento entre documentos.

## 10. Riscos e perguntas abertas

- **Efeito de track na carga** (`alreadyExist=false` default): decidir
  limpar-vs-carregar com teste (§4); é o único ponto onde a semântica atual
  é ambígua.
- **Sequências não-abertas/aninhadas:** modelo pode não existir até abrir a
  sequência; IDs dela só são expostos quando construída. Registry por
  documento com namespace timeline global cobre, mas bind acontece na
  construção de cada timeline — testar nesting.
- **`fromMltXml` copiando tudo** (§5): filtrar `kdenlive:mcp_id` dos params
  por defesa, mesmo hoje sendo caminho de carga.
- **Contrato vs. C++14:** o contrato congelado usa `std::optional`
  (C++17) e `tests/CMakeLists.txt:58/:68` força C++14 nos alvos de teste.
  Quem incluir `idregistry.h` num teste precisa de C++17 nesse alvo
  (decisão do A8/integração) ou o contrato muda. O resto do header é C++14.
- **Grupo** continua o elo fraco (JSON posicional, sem objeto MLT): se o
  campo `mcp_id` no JSON der problema com `fromJsonWithOffset` (paste com
  offset, `groupsmodel.cpp:950`), grupo estreia com id volátil e o resto
  não espera por ele.
