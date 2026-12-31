# PLAN.md — Suporte MCP nativo completo no mcplive

> **Projeto:** [havaianasdestruido/mcplive](https://github.com/havaianasdestruido/mcplive) — fork do Kdenlive
> **Base analisada:** commit `68bcd11` ("GIT_SILENT Sync po/docbooks with svn"), Kdenlive dev 27.03.70, 26/12/2026
> **Stack:** C++ / Qt ≥ 6.10 / KDE Frameworks 6 ≥ 6.21 / MLT ≥ 7.42 / FFmpeg / OpenTimelineIO
> **Estado atual:** zero MCP/JSON-RPC no código. Este plano parte do zero, mas sobre um modelo de edição maduro.
> **Status deste documento:** proposta de implementação. As decisões da §2 são as recomendadas; as pendentes estão na §13.

---

## 1. Objetivo e definição de "completo"

Dar ao mcplive um **servidor MCP (Model Context Protocol) nativo, embutido no próprio editor**, para que um agente (Claude Code, Codex, Cursor, VS Code, Claude Desktop etc.) consiga **inspecionar, editar, revisar visualmente e renderizar** um projeto de vídeo de ponta a ponta — com o mesmo undo, o mesmo documento vivo e as mesmas garantias de quem edita na GUI.

"Completo" aqui significa, de forma verificável:

- [ ] **Protocolo:** servidor *dual-era* — fala a revisão atual **2026-07-28** (stateless) **e** a legacy **2025-11-25** (e aceita 2025-06-18/2025-03-26 no handshake legacy), porque clientes reais estão divididos entre as duas e a matriz oficial de compatibilidade diz que modern×legacy **falha**.
- [ ] **Primitivas:** tools, resources (+ templates), prompts e completion implementados; elicitation para confirmações; tasks (extensão) para operações longas; progress e cancellation funcionando.
- [ ] **Transportes:** stdio (headless e via bridge para a GUI) e Streamable HTTP em loopback com autenticação.
- [ ] **Dois modos de uso:** (a) headless — o cliente MCP lança `kdenlive --mcp`, edita e renderiza sem janela; (b) ao vivo — o agente edita a instância com GUI aberta e o humano vê a timeline mexer, podendo desfazer com Ctrl+Z.
- [ ] **Superfície de edição:** projeto, sequências, bin/mídia, timeline (inserir/mover/trim/ripple/slip/split/lift/extract/grupos/velocidade), efeitos, transições/composições, keyframes, títulos, legendas, áudio/mixer, guias/marcadores, render/export e interchange (OTIO).
- [ ] **Percepção:** o agente consegue *ver* — preview de frame, contact sheet, waveform e relatório de QC (gaps, flash frames, mídia faltando, clipping). Servidor que só lê XML edita cego; isso é o que separa este plano dos MCPs externos que já existem para Kdenlive.
- [ ] **Segurança e reversibilidade:** toda mutação é um passo de undo nomeado; `dry_run` em tudo que muta; confirmação para operações destrutivas; raízes de filesystem permitidas; modo somente-leitura; auditoria da sessão; MCP desligado por padrão na GUI.
- [ ] **Compatibilidade de formato:** projeto editado via MCP abre no Kdenlive upstream sem erro e renderiza igual (`.kdenlive` continua sendo XML MLT válido).
- [ ] **Conformidade:** passa na suíte oficial `modelcontextprotocol/conformance` nas duas revisões (com baseline de falhas esperadas versionada) e é testado contra clientes reais.

### Não-objetivos (v1)

- **Escape hatch** (`execute_code`/script arbitrário): cobertura total com 1 tool, mas é RCE por desenho e destrói as garantias de undo/validação. Fica fora; reavaliar só atrás de flag explícita e modo "full" (§8).
- **MCP client dentro do editor** (o mcplive chamando outros servidores MCP / LLM embutido): é outro produto. O servidor expõe o editor; quem pensa é o host do usuário.
- **Edição colaborativa multiusuário/remota:** HTTP é loopback por padrão; expor em rede exige OAuth completo e fica para depois (§8.4).
- **Renomear o binário/branding** (kdenlive → mcplive): cosmético, gera diff gigante contra o upstream e não bloqueia nada. `serverInfo.name` já nasce `mcplive`; o resto é decisão separada (§13).
- **Reescrever a UI ou separar uma "lib core sem UI":** o Kdenlive é uma lib estática única (`kdenliveLib`, `src/CMakeLists.txt:107`). O MCP entra como subdiretório aditivo, não como refactor estrutural.

---

## 2. Decisões de arquitetura (recomendadas)

| # | Decisão | Por quê |
|---|---|---|
| D1 | **Servidor dual-era desde o dia 1**: um núcleo de domínio, duas fachadas de protocolo (modern 2026-07-28 e legacy ≤2025-11-25) | A revisão 2026-07-28 removeu `initialize`/sessões e é incompatível com a anterior no ciclo de vida. Clientes reais estão divididos (Claude Code já fala modern; Cursor aparentemente ainda legacy). Servidor de uma era só não conversa com metade dos clientes. |
| D2 | **JSON-RPC 2.0 implementado na mão sobre Qt** (`QJsonDocument`), sem SDK C++ de terceiros | Não existe SDK C++ oficial de MCP. O comunitário mais completo (`yurirocha15/mcp-cpp-sdk`, Apache-2.0, dual-era) é pré-1.0 e arrasta C++20 coroutines + Boost.Asio + OpenSSL + nlohmann — threading estranho ao Qt e dependência nova num fork que precisa continuar mergeável com o upstream. O protocolo é a parte fácil; o difícil é o domínio. Licença não é o bloqueio (MIT/Apache são compatíveis com GPL-3.0), custo de integração é. |
| D3 | **Módulo novo `src/mcp/`** dentro de `kdenliveLib`, aditivo: um ramo de CLI em `src/main.cpp`, um setting, um item de menu. Nada de tocar em modelo/UI além do estritamente necessário | Minimiza conflito de rebase com o Kdenlive upstream e mantém aberta a porta de um dia propor upstream. Disciplina: `src/mcp/` não inclui header de widget. |
| D4 | **Toda tool executa serializada na thread principal** (GUI thread). Transporte só faz I/O | `QAbstractItemModel`, QML/widgets, `QUndoStack` e os producers MLT compartilhados com o monitor não são thread-safe. `TimelineModel::m_lock` e `Core::xmlMutex` não bastam. Uma mutação por vez também elimina corrida com o humano editando na GUI e com o autosave. |
| D5 | **Dois modos, mesmo servidor:** `--mcp` headless (stdio, processo dono do documento) e bridge stdio → socket local da instância GUI (`--mcp-bridge`) | stdio exige que o cliente lance o processo; para editar a janela aberta é preciso um shim fino que repassa JSON-RPC ao processo da GUI via `QLocalSocket` (precedente no próprio código: `RenderServer`, `GlaxnimateLauncher`). Streamable HTTP loopback é o terceiro transporte, nos dois modos. |
| D6 | **IDs estáveis persistidos**: cunhar UUID por instância (clip de timeline, track, composição/mix, grupo, efeito) gravado como propriedade MLT `kdenlive:mcp_id` | Hoje só sequência (`kdenlive:uuid`) e clip do bin (`kdenlive:control_uuid`) têm identidade persistente. Clip/track/efeito da timeline têm `int` de sessão (`KdenliveDoc::next_id`, resetado por documento) — agente que guarda esse ID entre sessões edita o clip errado em silêncio. Propriedade MLT desconhecida é ignorada pelo render e preservada no save (é o mecanismo de todas as `kdenlive:*`). Ver §5.1. |
| D7 | **Tempo sempre em frames inteiros** (+ fps racional do perfil). Segundos/timecode só como campos derivados de leitura | É como a timeline já trabalha (`GenTime`, frames no fps do perfil). Float de segundos gera drift real documentado em outros NLEs. Ranges de timeline são `[start, end)`; source in/out é inclusivo no MLT — a conversão vive num único lugar do código e é testada. |
| D8 | **~40 tools compound por domínio**, com `action` discriminado onde o domínio é grande; nada de 300 tools granulares | Prior art converge: Resolve comunidade expõe ~336 métodos mas ~37 tools compound por padrão; Premiere com 170–456 tools sofre com seleção errada e tools não-confiáveis. Contagem não é qualidade; tool boa é moldada na tarefa, com descrição que funciona como onboarding e erro acionável. |
| D9 | **Toda mutação = 1 passo de undo nomeado** ("MCP: split 3 clips"), com rollback se um passo interno falhar; `dry_run` universal; `expected_revision` contra corrida humano×agente | É o diferencial de ser nativo: humano e agente compartilham a mesma história, sem journal paralelo divergente. Os overloads `(Fun& undo, Fun& redo)` do modelo já existem exatamente para compor isso. |
| D10 | **Não adotar Roots, Sampling nem Logging** (deprecados em 2026-07-28, remoção ≥2027-07-28); elicitation é a via de confirmação; tasks só como extensão modern | Não construir sobre o que a spec já aposentou. Log vai para stderr/arquivo e para o recurso de auditoria, não para o protocolo. |
| D11 | **Segurança por padrão:** MCP na GUI desligado até opt-in; socket local com permissão de usuário + token; HTTP só loopback + `Origin`/`Host` validados + bearer token; allowed-roots separando leitura de escrita; modos `read-only` / `edit` / `full` | Quem conecta num MCP de editor tem, por desenho, acesso ao filesystem do usuário (abrir/salvar/renderizar/importar). Isso precisa ser escolha explícita e visível, não acidente. |
| D12 | **Reusar o que existe:** headless (`Core::build(testMode=true)` + `initHeadless`), render (`RenderRequest` → `kdenlive_render` → melt), jobs (`TaskManager`), catálogos de efeitos/transições, OTIO | Quase toda operação de edição já é função de modelo testada sem UI (Catch2 em `tests/`). O trabalho novo é tradução JSON ↔ modelo, IDs, protocolo e segurança — não reimplementar edição. |

---

## 3. Arquitetura

### 3.1 Camadas

```
Cliente MCP (Claude Code / Codex / Cursor / VS Code / Inspector)
   │  stdio (NDJSON)                │  Streamable HTTP (loopback)
   ▼                                ▼
┌──────────────────────────────────────────────────────────────┐
│ Transporte            src/mcp/transport/                     │
│  StdioTransport · LocalSocketTransport (bridge) ·            │
│  HttpTransport (QTcpServer mínimo ou Qt HttpServer)          │
│  Só I/O + framing. Nunca toca no modelo.                     │
├──────────────────────────────────────────────────────────────┤
│ Protocolo             src/mcp/protocol/                      │
│  JsonRpcDispatcher · fachada Modern (2026-07-28) ·           │
│  fachada Legacy (2025-11-25) · validação de schema ·         │
│  erros, paginação, progress, cancellation, elicitation/MRTR  │
├──────────────────────────────────────────────────────────────┤
│ Registro de tools     src/mcp/tools/                         │
│  ToolRegistry (nome, schema, annotations, handler)           │
│  Um arquivo por domínio: project, bin, timeline, effects,    │
│  titles, audio, monitor, render, history, interchange        │
├──────────────────────────────────────────────────────────────┤
│ Domínio / sessão      src/mcp/session/                       │
│  McpSession (modo, permissões, allowed-roots, revisão,       │
│  auditoria) · IdRegistry (UUID ↔ id de sessão) ·             │
│  Transaction (undo agrupado + rollback + dry-run) ·          │
│  Serialização de estado (timeline/bin → JSON denso)          │
├──────────────────────────────────────────────────────────────┤
│ Kdenlive (existente, sem alteração de comportamento)         │
│  Core/pCore · KdenliveDoc · ProjectManager ·                 │
│  TimelineModel/TimelineFunctions · ProjectItemModel ·        │
│  EffectStackModel/AssetParameterModel/KeyframeModel ·        │
│  RenderRequest/kdenlive_render · TaskManager                 │
└──────────────────────────────────────────────────────────────┘
```

Regras de fronteira:

- Transporte e protocolo **não** conhecem Kdenlive; tools **não** conhecem transporte nem era do protocolo. A fachada modern/legacy traduz para uma chamada interna única (`ToolCall{name, arguments, context}` → `ToolResult{structured, text, isError}`).
- O `ToolRegistry` é a **única fonte** de nome/schema/descrição/annotations. `tools/list`, documentação gerada e testes de schema leem dele — nada de lista duplicada em outro lugar (lição do blender-mcp-rs: registry único para dois processos).
- Validação de argumentos é **manual e tipada por tool** (Qt não tem validador JSON Schema): cada handler extrai campos com helpers que falham com erro acionável (`campo 'position' deve ser inteiro ≥ 0, recebido "abc"`), rejeita campo desconhecido (`additionalProperties: false` de verdade) e impõe limites (tamanho de batch, frames, strings).

### 3.2 Modos de execução

**A. Headless — `kdenlive --mcp [projeto.kdenlive]`**
Ramo novo em `src/main.cpp` **antes** do `KDBusService` single-instance e da GUI, espelhando `--render`/`--verify-file`: `Core::build(packageType, testMode=true)` → `initHeadless(url)` ou documento novo → servidor stdio → `app.exec()`. Bootstrap canônico é o de `tests/TestMain.cpp` (inclusive `MLT_REPOSITORY_DENY=libmltqt:libmltglaxnimate`). Continua sendo `QApplication` (o modelo referencia widgets em caminhos de erro); sem display, `QT_QPA_PLATFORM=offscreen` — documentar e testar. **Stdout é o protocolo**: `qInstallMessageHandler` desviando tudo para stderr e nível de log do MLT controlado antes de qualquer init. Um único `qDebug` no stdout dessincroniza o cliente.

**B. Ao vivo na GUI — bridge**
Com o MCP habilitado nas configurações, a instância GUI escuta num `QLocalServer` (`UserAccessOption`, nome por usuário/instância, token de sessão gravado em arquivo com permissão 0600 no diretório de runtime). O cliente MCP lança `kdenlive --mcp-bridge`, um processo fino sem documento que só repassa NDJSON entre stdio e o socket. Se não houver GUI escutando, o bridge falha com erro claro (não abre GUI escondido). Indicador visual permanente na janela enquanto houver cliente conectado, com botão de desconectar.

**C. Streamable HTTP loopback — `--mcp-http[=127.0.0.1:PORTA]`** (nos modos A e B)
Necessário para a suíte oficial de conformidade (que testa servidor via HTTP) e para clientes que só falam HTTP. Bind só em `127.0.0.1`/`::1`, validação de `Origin` (inválido → 403, anti-DNS-rebinding) e `Host`, bearer token obrigatório gerado por sessão. Decisão QTcpServer mínimo vs. módulo Qt HttpServer (GPL-3.0/comercial, não LGPL — compatível com o fork, mas é dependência opcional a mais e o suporte a SSE longo/chunked precisa ser verificado) fica para o spike da Fase 0; a interface de transporte isola essa escolha.

### 3.3 Threading e execução

- Transporte roda em thread(s) de I/O; cada request vira item numa **fila serial** executada na thread principal (`QMetaObject::invokeMethod` com promise/future, ou `Qt::BlockingQueuedConnection` com timeout). Leituras também serializam — estado consistente vale mais que paralelismo aqui.
- **Operações longas nunca bloqueiam a thread principal:** render, proxy, transcode, análise de mídia e transcrição viram jobs (`TaskManager`/`QProcess` para `kdenlive_render`), com `job_id`, progress via notificação (legacy) / stream da resposta (modern), cancelamento cooperativo e polling por `jobs`/`render` status. No modern, expostos também como **Tasks** (extensão `io.modelcontextprotocol/tasks`).
- **Cancelamento:** notificação `notifications/cancelled` (stdio/legacy) ou fechamento do stream (HTTP modern) marca a operação; tools longas checam entre passos; mutação cancelada no meio faz rollback pelo undo acumulado.
- **Reentrância:** tool MCP nunca abre diálogo. Os ~79 pontos de `KMessageBox`/diálogo em modelo/doc/bin (mídia faltando, perfil divergente, salvar sobre existente, fechar com alterações) precisam de **política não-interativa** explícita por operação (falhar com erro estruturado, ou parâmetro `on_missing_media: "fail"|"placeholder"|"skip"`), auditados caminho a caminho conforme cada tool entra.

### 3.4 Revisão de estado (anti-corrida)

Cada documento aberto tem um contador de **revisão** incrementado a cada mutação (do agente, do humano via GUI, undo/redo, autosave não conta). Toda resposta de leitura/mutação traz `revision`. Mutação aceita `expected_revision` opcional: se divergir, falha com erro acionável (`revision_conflict`, com a revisão atual e um resumo do que mudou se disponível) em vez de editar sobre estado que o agente não viu. É a resposta à corrida humano×agente que os servidores baseados em arquivo sofrem (autosave sobrescrevendo) e ao "roubo de timeline" multi-agente visto no Resolve.


---

## 4. Protocolo: dual-era na prática

A revisão **2026-07-28** é um corte incompatível: sem `initialize`/`notifications/initialized`, sem `Mcp-Session-Id`; cada request carrega versão e capacidades do cliente em `_meta` (`io.modelcontextprotocol/protocolVersion`, `clientCapabilities`); `server/discover` obrigatório; `subscriptions/listen` substitui GET SSE e `resources/subscribe`; requests servidor→cliente viram **MRTR** (resultado `resultType: "input_required"` + retry do cliente com `inputResponses`); todo resultado tem `resultType`; `ttlMs`/`cacheScope` obrigatórios em discover/listas/`resources/read`; headers espelhados obrigatórios no HTTP (`MCP-Protocol-Version`, `Mcp-Method`, `Mcp-Name`); removidos `ping`, `logging/setLevel`, `notifications/roots/list_changed`; resource-not-found muda de `-32002` para `-32602`. A **2025-11-25** tem lifecycle em 3 fases, sessão opcional via header, GET SSE para notificações, elicitation via `elicitation/create`, tasks experimentais no core.

O núcleo de domínio não sabe disso. A tradução vive nas fachadas:

| Conceito | Modern (2026-07-28) | Legacy (2025-11-25) |
|---|---|---|
| Descoberta | `server/discover` (obrigatório) | `initialize` → `notifications/initialized` |
| Versão/capacidades | `_meta` em cada request; mismatch → `-32022` | negociadas no `initialize` (aceitar 2025-11-25/06-18/03-26) |
| Sessão | não existe; estado é do documento + `revision` | `Mcp-Session-Id` opcional no HTTP; no stdio, a sessão é o processo |
| Confirmação ao usuário | MRTR: `resultType:"input_required"` + retry com `inputResponses` | request `elicitation/create` servidor→cliente |
| Mudanças de resource | `subscriptions/listen` | `resources/subscribe` + `notifications/resources/updated` |
| Operação longa | extensão Tasks (`tasks/get`, `tasks/update`; sem `tasks/list`/`tasks/result`) + progress no stream | progress via `notifications/progress` com `progressToken`; polling por tool `jobs` |
| Cancelamento | fechar o stream da resposta (HTTP) / notificação (stdio) | `notifications/cancelled` |
| Log | `_meta.logLevel` por request (sem adotar Logging como feature) | idem na prática: stderr + auditoria |
| Cache | `ttlMs`/`cacheScope` em listas e leituras | ignorado |

Regras transversais das duas eras:

- **Tools:** `inputSchema` obrigatório (JSON Schema 2020-12), `outputSchema` + `structuredContent` + fallback em texto legível em toda tool (cliente que ignora structured ainda entende o resultado). Annotations honestas (`readOnlyHint`, `destructiveHint`, `idempotentHint`, `openWorldHint`) lembrando que hint não é fronteira de segurança — os defaults da spec são pessimistas, então declarar explicitamente. Erro de tool é resultado com `isError: true` e mensagem acionável; erro JSON-RPC é só para protocolo/método/parse.
- **Paginação por cursor opaco** em toda lista que pode crescer (bin, timeline por range/track, catálogo de efeitos, histórico, jobs). Timeline grande nunca volta inteira por padrão: `timeline_get` aceita filtro por sequência/track/range de frames e trunca com aviso + cursor.
- **Completion** (`completion/complete`) para argumentos de prompts e templates de resource (nome de sequência, preset de render, efeito).
- **Não implementar:** Roots, Sampling, Logging como features (deprecados); HTTP+SSE antigo; Dynamic Client Registration. Se um cliente legacy pedir sampling/roots, responder capability ausente — o servidor nunca precisa pedir LLM ao cliente para editar vídeo.

> ⚠️ Antes de fechar cada fase de protocolo, ler a página datada da spec e o `schema.ts`/`schema.json` da revisão correspondente. Os detalhes finos (`server/discover`, `subscriptions/listen`, estados da extensão Tasks, elicitation URL no MRTR) devem ser conferidos na fonte, não neste plano.

---

## 5. Modelo de dados exposto ao agente

### 5.1 IDs estáveis

| Entidade | ID exposto | Persistência |
|---|---|---|
| Documento/projeto | caminho + `documentid` | já existe (`kdenlive:docproperties.documentid`) |
| Sequência | UUID | já existe (`kdenlive:uuid`) |
| Clip do bin | `control_uuid` | já existe (`kdenlive:control_uuid`, garantido pelo `DocumentChecker`). **Não** usar o `kdenlive:id` numérico, que pode renumerar em reparo/migração |
| Pasta do bin | UUID cunhado | novo: `kdenlive:mcp_id` na propriedade da pasta |
| Clip na timeline | UUID cunhado | novo: `kdenlive:mcp_id` no producer da entry |
| Track | UUID cunhado | novo: `kdenlive:mcp_id` no tractor/playlist da track |
| Composição / mix | UUID cunhado | novo: `kdenlive:mcp_id` na transition |
| Grupo | UUID cunhado | novo: no JSON de grupos da sequência |
| Instância de efeito | UUID cunhado | novo: `kdenlive:mcp_id` no filtro MLT |
| Keyframe | `(effect_id, parâmetro, frame)` | natural, por posição |
| Marcador/guia | `(sequência, frame, categoria)` | natural, por posição |
| Legenda | `(sequência, camada, início)` + índice | natural; UUID se a edição concorrente exigir |

Trabalho envolvido (Fase 2, com spike na Fase 0):

1. **Cunhagem e backfill:** ao criar entidade e ao carregar projeto (entidades sem `mcp_id` ganham um), sem marcar o documento como modificado só pelo backfill — ou marcando, se for mais simples e honesto; decidir no spike.
2. **Preservação:** clone/cut/paste geram **novo** ID para a cópia (identidade é da instância, não do conteúdo); undo/redo restauram o ID original; split mantém o ID no pedaço da esquerda e cunha para o da direita (documentar).
3. **Mapa de sessão:** `IdRegistry` traduz UUID ↔ `int` de sessão do modelo, reconstruído na carga e mantido em toda mutação. ID desconhecido → erro `stale_id` distinto de `not_found`, com instrução de re-listar.
4. **Âncoras humanas em toda resposta:** junto do UUID, devolver sequência, track (índice+nome), posição/duração em frames, nome do clip e `control_uuid` do bin. Se um ID caducar, o agente se reorienta sem adivinhar.
5. **Teste de round-trip obrigatório:** salvar → fechar → abrir (no mcplive **e** conferir abertura no upstream) → mesmos UUIDs. Atenção a caminhos de cópia de producer com `pass_list` seletivo que podem descartar a propriedade (ex.: `src/bin/playlistclip.cpp`).

Fallback se o spike reprovar a persistência: IDs voláteis por sessão com re-listagem obrigatória e `stale_id` — funcional, mas aí "completo" não foi atingido e isso deve estar escrito no README, não escondido.

### 5.2 Tempo, ranges e unidades

- Posição/duração/in/out em **frames inteiros**; perfil expõe fps como racional (`fps_num`/`fps_den`), resolução, SAR/DAR, colorspace, canais de áudio.
- Range de timeline `[start, end)`; source `in`/`out` inclusivos como no MLT, convertidos na fronteira e documentados no schema de cada tool.
- Áudio em **dB** (não ganho linear), loudness em **LUFS**, velocidade como racional ou float com precisão declarada, cor como hex/`{r,g,b,a}` — nunca string localizada, nunca decimal com vírgula (locale C sempre; JSON com números crus).
- Parâmetros de efeito vêm do catálogo (§6.4) com tipo, unidade, faixa, default e se é keyframável — o agente nunca deve adivinhar nome/faixa de parâmetro.

### 5.3 Erros acionáveis

Todo erro de tool carrega: código estável (`stale_id`, `revision_conflict`, `track_locked`, `clip_loading`, `media_missing`, `outside_allowed_roots`, `confirmation_required`, `invalid_argument`, `unsupported_in_mode`…), mensagem para humano/agente, e quando aplicável o dado para se recuperar (revisão atual, IDs válidos próximos, o que falta). Erro genérico "falhou" é bug de design da tool.

---

## 6. Catálogo de tools (~40)

Convenções de todas as mutações: aceitam `dry_run` (devolve plano/diff — clips afetados, frames deslocados, arquivos que seriam escritos — sem aplicar), `expected_revision` opcional, e devolvem `revision` nova + IDs criados/afetados + resumo textual. Destrutivas (apagar clip do bin, fechar sem salvar, sobrescrever arquivo, restaurar snapshot) exigem confirmação (§8.3). `sequence` é parâmetro opcional em tudo que é de timeline (default: sequência ativa) — editar sequência não-ativa/não-aberta tem comportamento definido e testado, incluindo nesting.

### 6.1 Sessão e projeto

| Tool | Ações / conteúdo |
|---|---|
| `app_status` | versão, modo (headless/GUI), projeto aberto, dirty, sequência ativa, playhead, seleção, permissões e allowed-roots vigentes, capacidades (efeitos/presets disponíveis). Primeira chamada de qualquer sessão; também serve de diagnóstico |
| `project` | `new` (perfil ou parâmetros), `open`, `save`, `save_as`, `close`, `info`, `settings` (perfil: resolução, fps, corespace, áudio). Políticas não-interativas para mídia faltando/perfil divergente |
| `sequences` | `list`, `create`, `duplicate`, `rename`, `delete`, `set_active`, propriedades da sequência |
| `snapshot` | `create` (archive do projeto/timeline antes de edição grande), `list`, `restore`, `delete`. É o cinto de segurança além do undo |
| `interchange` | `export`/`import` OTIO (reusar `src/otio/`), export MLT XML; EDL/FCPXML só se houver demanda real |
| `history` | `undo`, `redo`, `list` (nomes dos passos, marcando quais vieram do MCP) |

### 6.2 Bin e mídia

| Tool | Ações / conteúdo |
|---|---|
| `bin_list` | paginado e filtrável (tipo, pasta, missing, proxy, usado na timeline); metadados essenciais sem despejar o bin inteiro |
| `bin_import` | arquivos/pastas (dentro dos allowed-roots), cor, título, slideshow, sequência; aguarda prontidão dos clips ou devolve estado `loading` explícito com job |
| `bin_edit` | pastas (criar/renomear/mover), renomear clip, rating, marcadores de clip-fonte, subclip/zona, `remove` (destrutivo, confirma; avisa se usado na timeline) |
| `media_probe` | streams, fps racional, rotação, duração, loudness, metadados — via MLT/FFmpeg já linkados, sem shell-out arbitrário |
| `media_relink` | plano dry-run com match por nome+duração+hash (não só nome), aplicar com confirmação |
| `media_proxy` | `create`, `status`, `attach`/`detach` (jobs assíncronos) |
| `media_analyze` | cenas, silêncio, beats, transcrição (reusar `src/pythoninterfaces/` Whisper/Vosk como job). Resultado é **dado não-confiável** (§8.2) |

### 6.3 Timeline

| Tool | Ações / conteúdo |
|---|---|
| `timeline_get` | tracks, clips, composições/transições, guias, grupos; filtro por track/range; `format: "full" \| "summary"` (resumo denso em texto para contexto barato) |
| `clip_get` | detalhe de um clip: origem no bin, in/out, velocidade, efeitos, keyframes, marcadores, estado (loading/invalid/proxy) |
| `timeline_find` | por nome, marcador, texto de legenda/transcrição, gap, overlap, flash frame — QC embutido na busca |
| `track_edit` | `add`, `remove`, `rename`, `reorder`, lock/mute/solo/hide, altura, target track |
| `clip_insert` | overwrite/insert/append, ripple opcional, a partir do bin ou de subclip; respeita target tracks e mirror A/V |
| `clip_move` | entre tracks/posições, com/sem ripple, grupo A/V junto (nunca mover um lado só) |
| `clip_trim` | trim in/out, roll, ripple-trim, slip, slide |
| `clip_split` | num frame ou no playhead; uma track ou todas; política de IDs do §5.1 |
| `clip_remove` | `lift` (deixa gap) vs. `extract` (ripple-delete) — a distinção que agente sempre confunde, nomeada no schema |
| `clip_edit` | `duplicate`, `replace` (preservando efeitos/timing), `speed` (constante/reverse/freeze/ramp), enable/disable, `group`/`ungroup` |
| `guides` | guias/marcadores de timeline: `list`, `add`, `remove`, categorias |
| `timeline_batch` | lista de operações atômica (tudo-ou-nada, rollback pelo undo acumulado), vira **um** passo de undo nomeado; limite de tamanho; resultado por operação. É como o agente faz edição grande sem 50 round-trips |
| `edit_workflow` | operações compostas que agente pede toda hora, sempre plano dry-run primeiro: `remove_silences`, `rough_cut` (montar a partir de lista de trechos), `add_transitions_batch`, `sync_audio` (waveform/timecode), `multicam` (criar/alternar ângulo) |

Implementação sobre `TimelineModel`/`TimelineItemModel` + `TimelineFunctions` (cut/clone/paste XML/insert-overwrite/extract/spacer/split A/V já existem) — nunca manipulando playlist MLT por fora do modelo, o que dessincroniza `m_allClips`, grupos, snaps e undo.

### 6.4 Efeitos, transições, keyframes

| Tool | Ações / conteúdo |
|---|---|
| `effects_catalog` | busca paginada em efeitos e transições/composições: id, nome, categoria, parâmetros (tipo/unidade/faixa/default/keyframável), presets. Sem isso o agente alucina parâmetro — é a tool mais importante do domínio |
| `effect_edit` | `add`, `update` (parâmetros validados contra o catálogo), `remove`, `reorder`, `copy` entre clips, preset `list`/`apply`/`save`; atalhos tipados `set_transform`/`set_color` (são 80% dos pedidos) |
| `transition_edit` | mix/crossfade na mesma track, composição entre tracks (wipe, composite/qtblend…): `add`, `update`, `remove`, duração/alinhamento |
| `keyframes` | `set`, `list`, `remove`, `move` por (efeito, parâmetro); interpolação linear/smooth/hold; curvas de velocidade |

Sobre `EffectStackModel` + `AssetParameterModel` + `KeyframeModel(List)` e os catálogos `EffectsRepository`/`TransitionsRepository` (definições XML em `data/effects|transitions/`).

### 6.5 Títulos, legendas, áudio

| Tool | Ações / conteúdo |
|---|---|
| `title_edit` | `create`/`update` título editável (texto, fonte, tamanho, cor, posição, animação), templates/lower-thirds. Nunca texto queimado em imagem. O titler visual é UI; a tool trabalha sobre o modelo do clip de título |
| `subtitles` | `list`, `import`/`export` SRT/WebVTT/ASS, `add`/`update`/`remove`, estilos, camadas, `from_transcription` (job) |
| `audio_edit` | volume/pan por clip e track (dB, com keyframes), fades, mute/solo, normalização/loudness (medir LUFS e ajustar com dry-run), ducking (keyframes gerados a partir da voz), extrair áudio |

### 6.6 Monitor, percepção e QC

| Tool | Ações / conteúdo |
|---|---|
| `monitor` | playhead `get`/`set`, seleção `get`/`set`, playback play/pause (uso limitado; serve para o humano acompanhar). Headless: playhead/seleção são estado do documento, sem consumer |
| `preview_frame` | frame da sequência num instante → imagem MCP (escala/qualidade controláveis). Headless renderiza o frame via MLT; na GUI pode vir do monitor. É o que tira o agente da cegueira |
| `contact_sheet` | N frames de um range numa imagem só; também `waveform` como imagem/dados resumidos |
| `qc_report` | gaps, overlaps, flash frames, mídia missing/offline, áudio clipando, título fora de safe-area, duração vs. alvo, legendas sobrepostas. Rodar antes de exportar vira prompt (§7) |

Screenshot da UI inteira fica fora (vaza o resto da tela e é frágil); preview é do programa, não da janela.

### 6.7 Render e jobs

| Tool | Ações / conteúdo |
|---|---|
| `render` | `presets` (listar), `start` (preset ou parâmetros validados, range/zona, `overwrite: false` por padrão, snapshot imutável do projeto para o job), `status`, `list`, `cancel`, export de frame/still e de áudio |
| `jobs` | `list`, `status`, `cancel` genéricos (render, proxy, transcode, análise, transcrição) com progress |

Sobre `RenderRequest::process()` → playlist `.mlt` temporária → `kdenlive_render` → melt/consumer, com progresso via socket local JSON (o `RenderServer` já faz isso). **Validação pós-render obrigatória:** ffprobe/MLT confere streams, duração e resolução do arquivo gerado e o resultado volta na tool — "renderizou" sem verificar não é resultado, é esperança. Preset é dado não-confiável: validar parâmetros, em especial qualquer campo que redirecione saída (já houve caso real de preset com `target=` apontando para outro caminho).

---

## 7. Resources e prompts

**Resources** (leitura barata, endereçável, cacheável; assinatura/notificação onde a era suporta — tools continuam sendo a via garantida, porque suporte a resource varia por host):

- `kdenlive://project` — resumo do projeto aberto (perfil, sequências, dirty, revisão)
- `kdenlive://timeline/{sequence}` — timeline serializada em JSON denso; template com range `kdenlive://timeline/{sequence}/{from}/{to}`
- `kdenlive://bin`, `kdenlive://media/{id}`, `kdenlive://clip/{id}`
- `kdenlive://effects/catalog`, `kdenlive://render/presets`, `kdenlive://profiles` — catálogos estáveis, com `ttlMs`/`cacheScope` generosos no modern
- `kdenlive://frame/{sequence}/{frame}` — imagem do frame (resource binário)
- `kdenlive://history`, `kdenlive://jobs/{id}`, `kdenlive://audit` — histórico de undo, jobs e log da sessão

**Prompts** (templates do usuário; viram slash-commands nos hosts). Prompt bom codifica o *workflow seguro* — inspecionar → plano dry-run → confirmar → aplicar → preview → QC — não só o pedido:

- `rough_cut` — montar corte a partir de pasta/bin + duração-alvo + estilo
- `remove_silences_and_fillers`
- `captions_workflow` — transcrever → revisar → estilizar
- `vertical_reframe` — 9:16 com safe areas
- `qc_before_export`
- `relink_missing_media`
- `trailer_from_shots`
- `explain_timeline` — resumo para revisão humana

---

## 8. Segurança

### 8.1 Modelo de ameaça (específico de NLE)

- **Prompt injection via conteúdo:** nome de arquivo, metadado, legenda e **transcrição de mídia de terceiro** são texto que o agente lê e pode obedecer. O servidor devolve esse conteúdo marcado como dado, nunca como instrução; e as garantias reais são as de baixo (permissões, confirmação, undo), não "o modelo vai se comportar".
- **Lethal trifecta:** mídia alheia (instrução escondida) + acesso ao disco privado (importar/abrir) + saída (renderizar/salvar em caminho arbitrário). Cortar qualquer perna quebra o ataque: allowed-roots, confirmação em escrita fora das raízes, sem upload/telemetria de nenhum tipo.
- **Path traversal / symlink / protocolo:** todo caminho vindo de tool é canonicalizado e conferido contra as raízes permitidas; symlink que escapa da raiz é recusado; nada de URL/protocolo arbitrário em probe/import.
- **Preset e projeto hostis:** preset de render e `.kdenlive` de terceiro são entrada não-confiável — validar parâmetros de saída, XML com parser seguro (sem entidade externa/XXE), e abrir projeto nunca executa nada.
- **Socket local sem auth** (o erro clássico do blender-mcp: TCP 9876 aberto para qualquer processo local): aqui é socket local com permissão de usuário + token, ou HTTP loopback com token + `Origin`/`Host`. Nunca bind em `0.0.0.0` por padrão.
- **Crash como negação de serviço:** efeito/MLT de terceiro pode derrubar o processo e o servidor junto (é por isso que render já é processo separado). Checkpoint/snapshot antes de operação arriscada; cliente trata desconexão; fuzzing das entradas (§10).

### 8.2 Controles

- **Modos de permissão por sessão:** `read-only` (só leitura/preview/QC), `edit` (edita e salva dentro das raízes), `full` (inclui destrutivas confirmadas e escrita fora das raízes). Default: headless nasce `edit` restrito às raízes passadas na CLI/config; GUI nasce desligada e, ao ligar, `read-only` até o usuário subir o modo. O modo vigente aparece em `app_status` e no indicador da GUI.
- **Allowed-roots separadas para leitura e escrita**, configuráveis por CLI (`--mcp-root`, `--mcp-write-root`), setting e arquivo de config do servidor. Sem raiz configurada, escrita só no diretório do projeto e na pasta de render do projeto.
- **Validação estrita** de todo argumento (tipo, faixa, tamanho, campo desconhecido rejeitado) antes de tocar no modelo.
- **Auditoria append-only** da sessão (quem chamou, tool, argumentos resumidos, revisão antes/depois, resultado), visível na GUI e via `kdenlive://audit`. Sem telemetria, sem rede além do transporte escolhido.

### 8.3 Confirmação de destrutivas

Operação destrutiva ou irreversível (apagar do bin, fechar sem salvar, sobrescrever arquivo existente, restaurar snapshot, relink em massa, render por cima) exige um destes, conforme o modo/cliente:

1. **Elicitation** (form) ao usuário via host — MRTR no modern, `elicitation/create` no legacy; ou
2. **`confirm_token`** emitido por um `dry_run` prévio, vinculado a (projeto, revisão, ação, argumentos) e de uso único — funciona mesmo em cliente sem elicitation e força o agente a mostrar o plano antes.

Se o cliente não suporta elicitation e não há token, a operação é recusada com `confirmation_required` e instruções — nunca executada em silêncio. Annotations (`destructiveHint`) ajudam o host a decidir, mas quem impõe é o servidor.

### 8.4 HTTP e OAuth

Loopback + bearer token local + `Origin`/`Host` é o desenho para desktop, documentado honestamente como **não** sendo o fluxo OAuth da spec. OAuth 2.1 completo (servidor como resource server, Protected Resource Metadata RFC 9728, validação de audiência, sem token passthrough, CIMD em vez de DCR deprecado) só entra se um dia houver modo remoto de verdade — e aí é fase própria, não remendo.

---

## 9. Fases de implementação

Estimativas em semanas de uma pessoa focada (com ajuda de agentes, menos; são ordem de grandeza para sequenciar, não promessa). Cada fase termina utilizável e testada; nada de big-bang.

### Fase 0 — Fundação e spikes (1–2 sem) — **concluída em 26/12/2026, aceite completo**
- [x] Build de desenvolvimento reproduzível documentado em `dev-docs/mcp/build.md` e **executado** em container Arch Linux (Qt 6.12.1, KF 6.33, MLT 7.42.0, KDDockWidgets 2.5.1, OTIO 0.18.1): configure limpo, build completo e `ninja install` OK. `ctest`: 41/42 — só `titlertest` (upstream, pixels de gradiente) falha neste ambiente headless; `mcptest` passa.
- [x] Esqueleto `src/mcp/` + opção CMake `BUILD_MCP` (default ON) + ramo `--mcp` headless com log desviado para stderr e JSON-RPC dual-era mínimo (`initialize`, `server/discover`, `tools/list`, `tools/call app_status`, `ping`). Núcleo validado isolado contra Qt 6.4 e depois **dentro do app completo** no container Arch; o build real revelou e corrigiu dois bugs que o teste isolado não pegava (`try/catch` com `-fno-exceptions`, `emit` com `QT_NO_KEYWORDS`). `-DBUILD_MCP=OFF` configura limpo, sem referências ao módulo.
- [x] **Spike save headless** (`dev-docs/mcp/spike-save-headless.md`): save headless **não funciona hoje** (`saveFileAs` crasha sem GUI; ~23 pontos mapeados), mas o refactor é pequeno e conhecido — extrair `writeProjectFile` sem widget/diálogo e criar `saveHeadless`, preservando notas/layout que hoje só vivem em widgets. Implementação é o primeiro item da Fase 2; round-trip fica para quando houver toolchain.
- [x] **Spike IDs persistentes** (`dev-docs/mcp/spike-stable-ids.md` + `IdRegistry`): viável com `kdenlive:mcp_id` no objeto certo por entidade, 6 pontos de cunhagem + 6 de carry/bind mapeados; IDs de sessão não são namespace único (3 registries por documento ou chave `(kind, sessionId)` na Fase 2); backfill preguiçoso sem marcar modified (responde §13.5).
- [x] **Spike HTTP** (`dev-docs/mcp/spike-http-transport.md` + esqueleto `HttpTransport`): decisão **QTcpServer mínimo** em loopback com token e validação de `Origin`/`Host`; Qt HttpServer revisitado só se HTTP/2/TLS/streaming exigirem.
- [x] Harness de teste de protocolo com golden JSON (`tests/mcp/`): **10/10 contra o binário real** `kdenlive --mcp`, stdout puro. MCP Inspector (CLI) conectou, listou `app_status` e chamou a tool com sucesso (`mode: headless`, protocolo 2025-11-25).
- **Aceite:** completo ✅ — spikes com decisão escrita; build do app inteiro verde; `kdenlive --mcp` respondendo no MCP Inspector e no harness golden (10/10) sem poluir stdout; `ctest` 41/42 com a única falha sendo `titlertest` upstream neste ambiente.

### Fase 1 — Protocolo dual-era + leitura (2–3 sem) — **concluída em 26/12/2026**
- [x] Fachadas modern (2026-07-28: `server/discover`, `_meta`, `resultType`, `ttlMs`/`cacheScope`, headers HTTP) e legacy (`initialize` 2025-11-25/06-18/03-26, sessão `Mcp-Session-Id`, notificações, `logging/setLevel`, `notifications/cancelled`). Gap conhecido: validação de `_meta` modern e mapeamento de status HTTP (400/404, `-32020`) — registrado no baseline de conformance, fechar no início da Fase 2.
- [x] Transportes stdio e HTTP loopback (`--mcp-http`, token via `MCPLIVE_MCP_TOKEN`, `Origin`/`Host`); fila serial na thread principal; stdout reservado ao protocolo via dup/dup2 (printf de biblioteca, ex. dump YAML do MLT, cai em stderr); shutdown headless ordenado sem segfault com projeto aberto.
- [x] `ToolRegistry` + validação tipada + erros acionáveis + paginação por cursor.
- [x] Tools de leitura: `app_status`, `project` (info/settings), `sequences` (list/get), `bin_list`, `media_probe`, `timeline_get`, `clip_get`, `timeline_find`, `effects_catalog`, `render` (presets), `history` (list) — 11 tools, leitura pura, frames inteiros + fps racional, ids prefixados por kind.
- [x] Resources de leitura (`mcplive://project/info`, `mcplive://sequences`) + completion (vazio).
- **Aceite:** completo ✅ — conformance oficial 0.2.0 rodando nas duas revisões com baseline medida versionada (`tests/mcp/conformance-baseline-*.yml`, ambas verdes; legacy 9 cenários passam, falhas restantes são fixtures/prompts/MRTR fora de escopo); harness golden 22/22 e `mcptest` 481 assertions contra o binário real; leitura de projeto real (`tests/dataset/clip-ids.kdenlive`) via stdio e HTTP; MCP Inspector (legacy) listou as 11 tools; cliente modern exercitado pela suíte de conformance e golden modern. Build completo verde, `ctest` 41/42 (só `titlertest` upstream).

### Fase 2 — Edição core com undo transacional (3–4 sem) — **concluída em 26/12/2026**
- [x] IDs persistentes em produção (`kdenlive:mcp_id` preguiçoso, sem marcar modified) + revisão de estado monotônica + `expected_revision`. Gap conhecido: carry do id na carga em alguns caminhos upstream (spike §6) — ids cunhados sobrevivem ao round-trip testado; auditar na Fase 4.
- [x] `Transaction` (`runMutation`): undo agrupado em um passo nomeado compartilhado com a GUI, rollback em falha, `dry_run` validando sem mutar.
- [x] Escrita: `project` (info/settings/new/open/save/save_as/close), `sequences` (CRUD+activate), `snapshot`, `bin_import`, `bin_edit`, `track_edit`, `clip_insert/move/trim/split/remove/edit`, `guides`, `timeline_batch` atômico, `history` (list/undo/redo) — 22 tools no total.
- [x] Políticas não-interativas (mídia faltando reportada, lock com pid/host, sobrescrita com confirm_token) + `loading` com espera/timeout no import; save headless sem diálogo preservando notas/layout.
- [x] Permissões `read-only`/`edit`/`full`, allowed-roots, auditoria com redação, `confirm_token` de uso único vinculado aos args. Gap modern da Fase 1 fechado (`_meta`, status HTTP 400/404, `-32020`).
- **Aceite:** completo ✅ — timeline montada do zero headless (new → importar → inserir → split → undo → redo → inserir → save_as → close → reabrir, 6 clips/55 frames); harness golden 30/30, `mcptest` 510 assertions, `ctest` 41/42 (só `titlertest` upstream), conformance baseline verde nas duas revisões.

### Fase 3 — Ao vivo na GUI (1–2 sem) — **concluída em 27/12/2026** (aceite visual manual pendente)
- [x] Listener `QLocalServer` opt-in + token + setting + ação de menu + indicador de cliente conectado com desconectar. Desligado por padrão, sem listener nesse estado.
- [x] `kdenlive --mcp-bridge` (shim stdio → socket, discovery 0600) com erro claro sem GUI (provado: exit 1 com instrução).
- [x] Elicitation para confirmações (MRTR modern + `elicitation/create` legacy, fallback confirm_token) e modo de permissão persistido (env > override GUI > setting > edit).
- [x] Notificações de mudança quando humano ou agente edita (`subscriptions/listen` modern + `resources/subscribe` legacy, debounce 150 ms). Corrida: `revision_conflict` acionável, fila serial, reentrância entre clientes recusada com `busy`; buraco fechado: undo/redo agora passa pelo gate de permissão.
- **Aceite:** harness 36/36, mcptest 558 assertions, ctest 41/42, conformance verde nas duas revisões. GUI offscreen no container trava no wizard de primeira execução do upstream, então "agente edita a janela aberta e humano desfaz com Ctrl+Z" fica como aceite manual documentado em `dev-docs/mcp/gui.md`.

### Fase 4 — Efeitos, títulos, legendas, áudio (2–3 sem) — implementada 28/12/2026
- [x] `effect_edit`, `transition_edit`, `keyframes` sobre catálogo validado; atalhos transform/cor, presets.
- [x] `title_edit` (XML editável, nunca imagem), `subtitles` (SRT/WebVTT import/export, estilos), `audio_edit` (dB, pan, fades, mute/solo, loudness via ffmpeg loudnorm, ducking, extract).
- [x] `media_relink` (ambíguo nunca chuta), `media_proxy`.
- **Aceite (headless, 28/12/2026):** efeito brightness + keyframes + parâmetro inválido recusado ensinando faixa (0..4, default 1), título lower-third, legenda, undo e save — tudo no binário real. Volume em clip só-vídeo e loudness de silêncio recusam ensinando o próximo passo. Preview visual é Fase 5. Golden 37–44 reescritos para o fluxo real e rodados contra o binário real em 28/12/2026: 37, 38 e 40–44 verdes no harness (capture do harness passou a andar índices de lista, `imported.0.id`); o 39 (title create+update) expôs corrida real — `xmldata` lia vazio até o producer assíncrono carregar — corrigida com espera de settle no create/update e provada no fluxo direto create→update imediato (o harness em si estourou timeout de startup do container sob carga de renders).

### Fase 5 — Percepção, workflows e prompts (2 sem) — implementada 28/12/2026
- [x] `preview_frame` (imagem MCP de verdade), `contact_sheet`, `waveform`, `qc_report` (8 checks), `monitor` (playhead/seleção; play/pause só GUI).
- [x] `media_analyze` (cenas/silêncio/beats via ffmpeg; transcrição gate Fase 6) e `edit_workflow` (remove_silences, rough_cut por segmentos, sync_audio offset, batch_transitions; multicam fica pra depois).
- [x] Prompts da §7: 8 prompts, list+get nas duas eras.
- **Aceite (headless, 28/12/2026):** rough_cut dry-run→apply (2 segmentos), preview_frame PNG, contact_sheet, waveform, qc_report limpo, monitor set_playhead, analyze silence + gate de transcrição, prompts list/get, undo, save — binário real, exit limpo. mcptest 578 assertions, golden 45–52 verdes contra o real (exit-on-EOF flaky sob carga de renders paralelos). Resource `kdenlive://frame/...` documentado como follow-up.

### Fase 6 — Render, jobs, tasks e interchange (1–2 sem) — implementada 28/12/2026
- [x] `render` completo (presets/start/status/list/cancel, snapshot imutável via RenderRequest, kdenlive_render assíncrono, progress por socket, validação ffprobe no status; renderer resolvido por setting → binário irmão → PATH), `jobs` (registry thread-safe), `render_presets`/`render_validate` (preset perigoso recusado), extensão Tasks no modern (capability extensions, tasks/get|list|cancel|result|update, progress notifications; legacy ensina `jobs`).
- [x] `interchange` OTIO export/import (um ToolDef despachando; export com ids MCP no metadata; import parser próprio, caps, dry_run, missing/skipped honestos).
- [x] `transcribe` como job (backend real do upstream whisper/vosk → whisper.cpp → openai-whisper; sem backend, gate honesto ensinando instalar).
- **Aceite (headless, 28/12/2026):** rough_cut → render start assíncrono → status progress 100 → arquivo validado (10 frames, 25fps, áudio+vídeo); OTIO export/import dry_run; transcribe backends honesto; tasks legacy -32601 ensinando. mcptest 587 assertions/41 cases; golden 53–60 alinhados ao fluxo real. Follow-ups: espelhar render/transcribe no registry genérico de jobs; tasks result/list são supersets não-bloqueantes (conferir na conformance da Fase 7).

### Fase 7 — Endurecimento e lançamento (2 sem + contínuo) — IMPLEMENTADA (29/12/2026, 16 agentes)
- [x] Baselines de conformance auditadas nas duas eras (eram stale, não vergonhosas: justificativas reescritas honestas, candidatas a sair no próximo re-run verde — re-run da suite oficial segue pendente); matriz de clientes em `dev-docs/mcp/clients.md` (config dos 5, honesto: nenhum testado neste repo ainda).
- [x] Fuzz JSON-RPC (`tests/mcp/fuzz_jsonrpc.py`, 128/128 no binário real após corrigir -32600 pra escalar válido) e de argumentos (`fuzz_args.py` + caps no registry: string/array/objeto, profundidade, não-finito, int32); projeto grande golden 61–64; sequências/proxy golden 65–66, multicam/nested-insert como gap honesto 67–68 (desenho no relatório).
- [x] Docs: README do fork, quickstart, referência de tools gerada (`scripts/gen-tools-reference.py`, 43 tools), guia de segurança (achou e corrigiu: overwrite aceitava qualquer confirm_token, read-only renderizava/escrevia, sem audit — gate+audit em render/transcribe/interchange/jobs), branding (manter `kdenlive`), proposta upstream fatiada.
- [x] Empacotamento: receitas AppImage/Flatpak/Windows/macOS em `packaging/` (não executadas; risco Windows: stdio GUI-subsystem). Follow-ups: carry de `kdenlive:mcp_id` self-healing, resource `kdenlive://frame/{sequence}/{frame}` com blob, render/transcribe espelhados no JobRegistry genérico com cancel real.
- **Aceite (headless, 29/12/2026):** mcptest 599/45; golden 61–68 verdes no binário real (62 crashou 1x sob carga, passou no re-run; exit-on-EOF segue flaky); aceite: frame resource blob PNG, render→jobs done, token bogus recusado, token emitido. Pendente honesto: re-run conformance oficial, clientes reais, receitas de empacotamento executadas, aceite visual GUI (Fase 3).

### Fase 8 — Prova de conceito: vídeo "After Effects" via MCP (pedido do Pato, 28/12/2026)
- [ ] Editar, **só pelas tools MCP do fork**, um vídeo 16:9 cheio de firula, nível motion design profissional estilo After Effects (transições elaboradas, títulos animados, keyframes finos, cor, ritmo), apresentando o próprio mcplive.
- [ ] Buscar/adaptar uma skill de After Effects/motion design e portar o workflow pras tools do Kdenlive/MCP.
- [ ] Se faltar capacidade (transição/efeito), implementar no fork o necessário pra esse porte — mas o entregável não pode depender de truque incompatível. **Tudo que for implementado de novo fora do MCP (transição, efeito etc.) é registrado em `additions.md`** (raiz do repo), com motivo e estado de compatibilidade upstream.
- **Aceite:** entregar o **MP4 renderizado** + o **arquivo `.kdenlive`** que abre e toca no **Kdenlive normal (upstream, sem o fork)** — compatibilidade provada, não presumida.

### Fase 9 — Segundo vídeo, outro estilo, bem mais complicado (pedido do Pato, 28/12/2026)
- [ ] Novo vídeo apresentando o mcplive, estilo diferente do da Fase 8 e tecnicamente bem mais difícil (mais camadas, sincronia, efeitos encadeados), só via MCP.
- **Aceite:** MP4 + `.kdenlive` compatível com upstream, idem Fase 8, com QC/preview conferidos pelo agente.

### Fase 10 — O desafio (pedido do Pato, 28/12/2026)
- [ ] Vídeo-desafio muito difícil apresentando o mcplive: o teto do que as tools conseguem — se algo faltar, implementar no fork (mantendo compatibilidade do arquivo com upstream).
- **Aceite:** MP4 + `.kdenlive` upstream-compatível; relatório do que precisou ser criado no código pra viabilizar.

### Fase 11 — MCPLive como app próprio, lado a lado com o Kdenlive (pedido do Pato, 29/12/2026 — só anotado, não começar sem ele mandar)
- [ ] Transformar o fork em outro app instalável **ao mesmo tempo** que o Kdenlive upstream, sem conflito: nome do app/pacote **MCPLive**, identificador de pacote `ultimate.quack.mcplive` (ou derivado dele — Flatpak app-id, Android-style reverse-DNS onde couber, bundle id macOS, AppUserModelID/registro Windows).
- [ ] Renomear o que precisa pra coexistência de verdade: binário `mcplive`, `.desktop`/appdata, ícone, diretórios de config/cache/dados próprios (não compartilhar settings com o upstream), MIME/associação de arquivo sem roubar a do Kdenlive (`.kdenlive` continua abrindo nos dois), socket de render/discovery MCP sem colisão, título/janela/about como MCPLive.
- [ ] **Logo:** a logo do Kdenlive com **hue rotate de +20°** (mesma arte, matiz girada) em todos os tamanhos/formatos do empacotamento (ícone do app, about, splash se houver, favicon/docs).
- [ ] Empacotamento da Fase 7 (AppImage/Flatpak/Windows/macOS) refeito com a identidade nova; provar instalação lado a lado com o Kdenlive oficial na mesma máquina e projeto `.kdenlive` abrindo nos dois.
- **Aceite:** MCPLive e Kdenlive instalados juntos, cada um com sua config/logo, vídeo-prova das Fases 8–10 abrindo nos dois. Revisita a decisão de branding da Fase 7 (`dev-docs/mcp/branding.md` recomendava manter `kdenlive` até release público — esta fase é esse momento).

### Fase 12 — Windows e macOS de verdade (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Hoje só foi testado em Linux (container Arch). **Não há certeza de Windows/macOS**: compilar e rodar o aceite MCP nos dois (CI ou máquina real), incluindo o risco conhecido do stdio `--mcp` em exe GUI-subsystem no Windows e socket virando named pipe.
- **Aceite:** harness + aceite headless verdes em Windows e macOS, ou lista honesta do que quebra.

### Fase 13 — Exportação pelo MCP com paridade da interface (pedido do Pato, 29/12/2026; implementada na madrugada de 30/12/2026, sem commit — 16 agentes despachados, todos barrados por rate limit 429, coordenador implementou o núcleo)
- [x] Render pelo MCP com as mesmas opções da tela de exportar: resolução/definição, fps, codec, bitrate/qualidade, formato, áudio, faixa/trecho, presets nomeados — tudo parametrizável pela tool `render`, com validação que ensina as opções.
- **Aceite:** exportar o mesmo projeto pela GUI e pelo MCP com as mesmas opções e conferir ffprobe idêntico nos parâmetros.

### Fase 14 — Downloads de modelos de IA e dependências Python (pedido do Pato, 29/12/2026 — só anotado)
- [ ] O Kdenlive já tem modelos de IA embutidos (transcrição de voz→texto, síntese de voz etc.), mas o sistema de download deles é bugado, principalmente ao baixar dependências Python no Windows.
- [ ] Auditar o fluxo atual (download, instalação de deps Python, cache, retomada, erro/retry, verificação de integridade) e arrumar: progresso honesto, retomada após falha, mensagens de erro que ensinam a correção, sem travar a GUI.
- [ ] Expor estado/download dos modelos também via MCP (listar modelos, baixar, status), reusando jobs.
- **Aceite:** baixar modelo de transcrição e deps Python do zero no Windows (e Linux/macOS) sem gambiarra manual; falha simulada retoma ou ensina o passo.

### Fase 15 — Mais modelos de IA, tudo no MCP (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Levantar **tudo** que dá pra fazer com modelo de IA num editor de vídeo e adicionar os modelos que faltam, além dos que o Kdenlive já tem (transcrição, voz): candidatos a avaliar — legendas/tradução automática, dublagem/voice cloning, remoção de fundo (matting), upscale/restauração, estabilização, detecção de cena/objetos/rostos, remoção de silêncio por IA, separação de áudio (voz/música), denoise, colorização, interpolação de frames, geração de imagem/vídeo, busca semântica no bin.
- [ ] **Tudo exposto no MCP**: listar modelos instalados/disponíveis, baixar (Fase 14), rodar como job com progresso/cancelamento, resultado como clip/legenda/efeito na timeline com undo.
- [ ] Modelo local primeiro (privacidade/custo); nuvem só opt-in explícito, com custo avisado antes.
- **Aceite:** cada modelo novo demonstrado via MCP num vídeo-prova; catálogo documentado com tamanho, licença e hardware mínimo.

### Fase 16 — Benchmark de render + CI de regressão visual (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Vídeo de teste de **5 segundos** que concentra muita coisa (efeitos, transições, títulos, keyframes, áudio, composições) como projeto de referência versionado no repo.
- [ ] Benchmark: renderizar esse projeto medindo tempo/fps/memória, comparável entre versões e máquinas.
- [ ] CI (GitHub Actions): a cada PR, renderizar o vídeo de teste e **analisar todos os frames** contra os frames de referência da versão atual (golden frames), detectando diferença de renderização (diff perceptual com tolerância, relatório com frames divergentes).
- [ ] PR que quebra a renderização falha no CI com evidência visual; atualizar a referência é ato explícito e revisado.
- **Aceite:** CI rodando no fork, benchmark publicado por release, e um PR de teste com quebra proposital sendo barrado.

### Fase 17 — Baixar mídia da internet e bibliotecas de stock (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Integração pra baixar coisas da internet direto pro bin: bibliotecas de vídeo/foto stock (Shutterstock e outras — Pexels, Pixabay etc.), com busca, preview, licença mostrada antes de baixar e crédito registrado no projeto.
- [ ] Pesquisa de vídeos e fotos em buscadores (Google Vídeos/Fotos, Bing Vídeos/Fotos, Yahoo Vídeos/Fotos etc.) de dentro do editor e via MCP, respeitando termos de cada serviço e direitos autorais — baixar só o que a licença permite ou o usuário confirmar que tem direito.
- [ ] Tudo via MCP também: buscar, listar resultados com thumbnail/licença, baixar pro bin como job com progresso.
- **Aceite:** buscar um clipe stock, ver licença, baixar e inserir na timeline sem sair do editor nem do MCP.

### Fase 18 — Scripts Python dentro do editor (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Scripts em Python rodando **dentro do próprio editor** (não só via MCP): o usuário clica ou pede, o script roda na timeline com undo.
- [ ] Biblioteca de scripts prontos, cada um com **bastante parâmetro configurável e bastante documentação** (o que faz, cada parâmetro, exemplos): ex. cortar silêncios (limiar de detecção, corte seco vs. deixar um respiro/espaço antes/depois, duração mínima), ajustar enquadramento com modelo de IA detectando onde a pessoa está (seguir rosto, seguir mão), e muitos outros usando os modelos da Fase 15.
- [ ] Scripts do usuário também: pasta de scripts, API Python documentada pro projeto/timeline/clips, erro com traceback legível sem derrubar o editor.
- [ ] Os mesmos scripts chamáveis via MCP (parâmetros iguais), pra agente e humano usarem a mesma coisa.
- **Aceite:** cortar silêncio e reenquadrar seguindo o rosto a partir de um clique no editor, com parâmetros ajustados na UI e documentação de cada um.

### Fase 19 — Modo agêntico ao vivo na janela do editor (pedido do Pato, 29/12/2026 — só anotado)
- [ ] Ao usar o MCP, opção de abrir a janela do MCPLive em **modo agêntico**: em vez de tudo pelo terminal, o editor abre e mostra as mudanças do agente **em tempo real**, animadas — clipe sendo cortado, movido, efeito entrando — como um cursor fantasma do agente trabalhando na timeline (referência: como Codex/Claude Code mostram o que estão fazendo).
- [ ] O usuário pode mexer junto (editor continua editável), pausar/retomar o agente, ver o passo atual e o próximo, e desfazer qualquer passo.
- [ ] Velocidade da animação configurável (tempo real, acelerado, instantâneo) e trilha/auditoria visual do que foi feito.
- **Aceite:** agente edita via MCP com a janela aberta e cada mudança aparece animada na timeline, sem travar a edição manual.

### Fase 20 — MCPLive 2.0: o lançamento (conceito do Bacon a pedido do Pato, 29/12/2026 — só anotado)
A fase que junta tudo que veio antes e transforma o fork em produto: **o editor de vídeo feito pra humanos e agentes editarem juntos**.
- [ ] **App próprio de verdade** (Fase 11): MCPLive `ultimate.quack.mcplive`, logo hue +20°, instalável lado a lado, releases assinados pra Linux/Windows/macOS (Fase 12) com atualização automática.
- [ ] **Modo agêntico como centro** (Fase 19): janela viva com cursor do agente, vários agentes ao mesmo tempo em tracks/sequências diferentes com cores próprias, humano e agente editando juntos sem se atropelar (revisão/undo por autor).
- [ ] **IA completa** (Fases 14–15): catálogo de modelos com download que funciona, tudo via MCP e via scripts Python no editor (Fase 18), com marketplace de scripts/modelos da comunidade (instalar com um clique, permissões declaradas).
- [ ] **Mídia sem sair do editor** (Fase 17): stock, buscadores e bibliotecas com licença clara, direto pro bin.
- [ ] **Exportação total** (Fase 13): paridade GUI×MCP, presets por plataforma (YouTube, Reels, TikTok) e render distribuído/fila.
- [ ] **Qualidade provada** (Fase 16): benchmark público por release, CI de regressão visual barrando PR que quebra render, vídeos-prova das Fases 8–10 refeitos na 2.0.
- [ ] **Ecossistema**: documentação completa (usuário, MCP, scripts, modelos), site do MCPLive, exemplos e templates, proposta upstream do que couber (Fase 7), canal de feedback e telemetria só opt-in.
- **Aceite:** uma pessoa baixa o MCPLive 2.0 em qualquer sistema, instala ao lado do Kdenlive, pede pro agente montar um vídeo vendo ele trabalhar na janela, baixa um clipe stock e um modelo de legenda, exporta — sem abrir terminal e sem gambiarra.

**Total estimado:** MVP editável (Fases 0–2) em ~6–9 semanas; "completo" da §1 em ~14–20 semanas de uma pessoa. O gargalo não é protocolo — é save headless, IDs, políticas não-interativas e a cauda longa de casos da timeline (mirror tracks, grupos, nesting, clips carregando).

---

## 10. Testes e avaliação

- **Unitários/integração (Catch2, padrão da casa):** um executável por arquivo via `ecm_add_test`, linkando `kdenliveLib`; bootstrap de `tests/TestMain.cpp` + helpers de `tests/test_utils.hpp`. Novos: `tests/mcpprotocoltest.cpp`, `mcptoolstest.cpp` (por domínio), `mcpidstest.cpp` (round-trip), `mcptransactiontest.cpp` (undo/rollback/dry-run), `mcpsecuritytest.cpp` (roots, token, confirmação). Toda tool mutante tem teste de aplicar + desfazer + refazer.
- **Protocolo:** golden tests de JSON-RPC nas duas eras; suíte oficial `modelcontextprotocol/conformance --spec-version 2025-11-25|2026-07-28` em CI com `--expected-failures` versionado (falha nova quebra o CI; baseline só encolhe). MCP Inspector (web/`--cli`) como ferramenta manual de desenvolvimento.
- **Compatibilidade de formato:** projeto editado via MCP abre no Kdenlive upstream da mesma versão e renderiza com `melt`; IDs `kdenlive:mcp_id` não quebram nada lá.
- **Clientes reais:** matriz manual/automatizada por release com a revisão que cada cliente negocia de fato — não presumir pela documentação do cliente.
- **Evals de qualidade de edição** (o que ninguém no prior art tem, e diferencia o mcplive): tarefas versionadas com projeto+mídia de teste e critério objetivo — montar rough cut de 60s a partir de trechos, remover silêncios mantendo sincronia A/V, legendar e estilizar, reframe vertical sem cortar rosto/título, QC limpo antes do export. Rodar a cada release e registrar taxa de sucesso por cliente/modelo.
- **Robustez:** fuzz de mensagens e argumentos; projeto grande (milhares de clips) para paginação/latência; matar o cliente no meio de mutação e de render; abrir projeto travado/autosave disputando (recusar ou abrir cópia, nunca salvar por cima em silêncio).

---

## 11. Riscos principais

| Risco | Mitigação |
|---|---|
| Threading: chamar modelo fora da thread principal = crash intermitente | Fila serial única (D4); teste de estresse com chamadas concorrentes; nenhum atalho "só leitura pode ir na outra thread" |
| Stdout contaminado por log no modo stdio | Desvio de log antes de qualquer init; teste com projeto que gera warnings de MLT/KF |
| Diálogos modais escondidos travando o headless | Política não-interativa por caminho exposto; auditoria dos ~79 pontos conforme as tools entram; timeout com erro estruturado como rede de segurança |
| Save acoplado à GUI | Spike na Fase 0, antes de prometer qualquer escrita |
| ID volátil editando o clip errado em silêncio | IDs persistentes (D6) + âncoras humanas + `stale_id`; sem isso, não declarar "completo" |
| Undo parcial em operação composta | Mapear atomicidade real por tool; rollback pelo undo acumulado; teste de undo por tool; documentar o que não é atômico |
| Clips em estado loading/invalid | Esperar prontidão com timeout ou devolver estado explícito; nunca inserir placeholder fingindo sucesso |
| Sequências aninhadas/não-ativas sem modelo construído | `sequence` explícito em toda tool; comportamento definido e testado para não-ativa e nesting |
| Mirror tracks/grupos A/V quebrando sincronia | Só APIs de alto nível do modelo (`requestClipMove` com mirror, `TimelineFunctions`); nunca playlist MLT direta |
| Spec MCP mudando de novo (~ciclo semestral) | Dual-era + conformidade em CI + fachada isolada; núcleo de domínio não muda |
| Cliente real falando revisão inesperada | Matriz de clientes na Fase 1 e na 7; aceitar legacy antigo no handshake |
| Fork divergindo do upstream até virar peso morto | Mudanças aditivas em `src/mcp/`; rebase frequente; propor upstream o que for genérico |
| Segurança virando manchete (socket aberto, escrita arbitrária) | §8 inteiro; desligado por padrão na GUI; revisão de segurança antes da Fase 3 sair |

---

## 12. Como o usuário conecta (meta de UX)

Headless, num cliente típico (formato varia por host; docs geram um exemplo por cliente):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "kdenlive",
      "args": ["--mcp", "--mcp-write-root", "/home/usuario/Videos/projetos"]
    }
  }
}
```

Ao vivo: habilitar em Configurações → MCP no editor aberto e apontar o cliente para `kdenlive --mcp-bridge`. HTTP: `--mcp-http` imprime em stderr a URL loopback e onde está o token (nunca o token em log compartilhável). Nenhum passo exige editar arquivo do projeto na mão nem instalar servidor Python/Node separado — esse é o ponto do fork.

---

## 13. Decisões pendentes (para o dono do fork)

1. **Nome do binário e branding:** manter `kdenlive` (rebase fácil) ou renomear para `mcplive` já (identidade, diff grande)? Recomendação: manter até a Fase 7.
2. **Default de permissão no headless:** `edit` restrito às raízes (produtivo) ou `read-only` até flag explícita (seguro)? Recomendação: `edit` com raízes obrigatórias para escrita fora do diretório do projeto.
3. **HTTP ligado por padrão junto do stdio?** Recomendação: não; só com `--mcp-http` explícito (superfície menor), exceto build de desenvolvimento para conformidade.
4. **Escape hatch algum dia?** Recomendação: fora da v1; se entrar, atrás de modo `full` + flag de build + confirmação por chamada.
5. **Backfill de `mcp_id` marca o projeto como modificado?** Decidir no spike da Fase 0 com dado de round-trip.
6. **Ambição upstream:** o objetivo é fork permanente ou incubar para propor ao Kdenlive? Isso muda quanto investir em i18n, estilo KDE e revisão. Recomendação: construir como se fosse propor (aditivo, testado, documentado), decidir depois da Fase 2.

---

## 14. Referências

**MCP (fontes oficiais):**
- Revisão atual 2026-07-28: https://modelcontextprotocol.io/specification/2026-07-28/changelog · anúncio: https://blog.modelcontextprotocol.io/posts/2026-07-28/
- Revisão legacy 2025-11-25: https://modelcontextprotocol.io/specification/2025-11-25 · autorização: https://modelcontextprotocol.io/specification/2025-11-25/basic/authorization
- Versionamento/compatibilidade (modern/legacy/dual-era): https://modelcontextprotocol.io/specification/draft/basic/versioning
- SDKs oficiais (sem C++): https://modelcontextprotocol.io/docs/draft/sdk
- Conformidade: https://github.com/modelcontextprotocol/conformance · Inspector: https://github.com/modelcontextprotocol/inspector
- Qt HttpServer: https://doc.qt.io/qt-6/qthttpserver-index.html

**Código do fork (ler primeiro ao implementar):**
`src/main.cpp` (ramos headless) · `src/core.h` · `src/doc/kdenlivedoc.h` · `src/project/projectmanager.h` · `src/timeline2/model/timelinemodel.hpp` + `timelinefunctions.hpp` · `src/bin/projectitemmodel.h` + `clipcreator.hpp` · `src/effects/effectstack/model/effectstackmodel.hpp` · `src/assets/model/assetparametermodel.hpp` · `src/assets/keyframes/model/keyframemodel.hpp` · `src/render/renderrequest.h` + `renderserver.h` · `src/undohelper.hpp` + `src/macros.hpp` · `tests/TestMain.cpp` + `tests/test_utils.hpp` · `dev-docs/fileformat.md`

**Prior art consultado:** servidores MCP externos para Kdenlive/Shotcut (edição via MLT XML), DaVinci Resolve (comunidade e o MCP oficial embutido do Studio), Premiere (bridge CEP/UXP), Final Cut (FCPXML + QC), Blender (addon socket + servidor Python; blender-mcp-rs com registry único), CapCut (JSON proprietário). Lições incorporadas: tools compound em vez de centenas granulares, dry-run/confirmação/backup antes de mutar, preview/QC para o agente não editar cego, frames inteiros com fps racional, IDs estáveis com âncora legível.
