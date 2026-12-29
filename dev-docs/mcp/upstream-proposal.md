<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Proposta upstream — o que do mcplive é genérico pro Kdenlive

Fase 7. Análise do que vale propor ao Kdenlive upstream (KDE Invent,
`invent.kde.org/multimedia/kdenlive`), em que fatias revisáveis, com que
riscos, e o que fica só no fork. Nada aqui foi proposto ainda; isto é o
plano, não um MR aberto.

## Princípio que já foi seguido (e por quê)

Desde a Fase 0 o fork foi desenhado pra continuar mergeável: módulo aditivo
`src/mcp/` dentro de `kdenliveLib`, atrás de `option(BUILD_MCP ... ON)`,
um ramo de CLI em `src/main.cpp`, um controller na GUI
(`src/mainwindow.cpp`), e **nenhum header de widget incluído por `src/mcp/`**
(PLAN.md D3). Fora de `src/mcp/`, o toque no upstream hoje é pequeno e
enumerável:

- `src/main.cpp` — ramos `--mcp` / `--mcp-bridge`, redirect de log pra stderr;
- `src/mainwindow.{cpp,h}` — `Mcp::McpGuiController` opt-in;
- `src/project/projectmanager.{cpp,h}`, `src/bin/projectclip.cpp` — caminho de
  save headless e carry de ids (ver §2.1/§2.2);
- `src/timeline2/model/{clip,timeline,track}model.hpp` — três declarações
  `friend` pro export OTIO do MCP ler o modelo (ver §2.4 — é o toque mais
  feio e o primeiro a eliminar numa proposta);
- `CMakeLists.txt` / `src/CMakeLists.txt` — opção `BUILD_MCP` e defines.

Isso significa que propor upstream **não** é "mandar o fork": é fatiar em
MRs pequenos, cada um defensável sozinho, na ordem do mais genérico e menos
controverso pro mais opinativo. Se um MR for recusado, os anteriores já
entregaram valor e o fork continua rebaseável sobre eles.

## 1. Inventário: o que é genérico

| Peça | Onde vive hoje | Genérico? | Depende de MCP? |
|---|---|---|---|
| Save headless sem diálogo | `projectmanager`, spike em `dev-docs/mcp/spike-save-headless.md` | Sim — qualquer automação/teste | Não |
| IDs estáveis persistidos (`kdenlive:mcp_id`) | `src/mcp/ids.*`, carry em bin/project | Sim — identidade estável de clip/track | Não (o nome é) |
| Render programático validado | `src/mcp/tools/render_tools.*`, `render_validate.*` | Sim — fila/CI/batch | Não |
| OTIO export/import headless | `src/mcp/tools/interchange_*.cpp` | Sim — upstream já tem OTIO, mas acoplado à GUI | Não |
| Jobs/progresso genéricos | `src/mcp/jobs.*` | Parcial — conceito sim, forma é nossa | Não |
| Servidor MCP em si | `src/mcp/` (~24k linhas com tools) | É a proposta grande | — |
| Tools de percepção/QC/workflows | `src/mcp/tools/perception_*`, `workflow_tools.*` | Só dentro do MCP | Sim |
| Prompts, Tasks, dual-era | `src/mcp/prompts.*`, `tasks.*`, `protocol/` | Só dentro do MCP | Sim |
| Permissões/allowed-roots/auditoria | `src/mcp/permissions.*` | Só dentro do MCP | Sim |
| Transições/efeitos novos (`additions.md`) | — (nenhum ainda) | Caso a caso | Não |

## 2. As peças genéricas, uma a uma

### 2.1 Save headless (MR 1 — o mais fácil de aprovar)

**Problema upstream:** `ProjectManager::saveFile()/saveFileAs()` desreferencia
monitor/widgets e abre diálogos; sem GUI, crasha ou perde dados silenciosamente
(notas, layout, sequências abertas vivem em widgets e são reescritos no save).
A serialização em si (`projectSceneList()`) já é headless-safe e exercitada
pelos testes. Detalhe completo no spike.

**Proposta:** extrair o núcleo `writeProjectFile(path, options, error)`
compartilhado; `saveFileAs` vira wrapper GUI; caminho headless retorna erro
em vez de diálogo modal. ~150–250 linhas movidas em ~4 arquivos, **sem mudança
de formato**.

**Por que upstream aceitaria:** beneficia testes, batch, thumbnailer e
qualquer automação — não só MCP. É refactor com comportamento preservado,
o tipo de MR que mantenedor revisa sem medo.

**Risco:** baixo. O cuidado é não perder os dados que só vivem em widgets
(preservar o que já estava no arquivo quando não há GUI) — isso precisa de
teste de round-trip no MR.

### 2.2 IDs estáveis de clip/track/bin/sequence (MR 2)

**Problema:** objetos da timeline não têm identidade estável entre sessões
que uma ferramenta externa possa guardar. O fork cunha UUID preguiçosamente
(só quando alguém pede, sem marcar o documento como modificado) e persiste
em `kdenlive:mcp_id`, propriedade MLT que o upstream ignora ao abrir —
**o arquivo continua abrindo no Kdenlive normal**, que é a regra do fork.

**Proposta:** mesma mecânica com nome neutro (ex.: `kdenlive:stable_id`),
cunhagem preguiçosa, e o carry correto nos caminhos de cópia de producer
(`pass_list` seletivo pode descartar a propriedade — gap conhecido, auditado
na Fase 7 pelo a15; **não propor antes dessa auditoria fechar**, senão o MR
nasce com o bug que a gente já conhece).

**Por que upstream aceitaria:** identidade estável serve pra qualquer
integração (scripts, OTIO round-trip, testes), não só agente de IA.

**Risco:** médio-baixo. Discussão provável: nome da propriedade, se cunhar
deve marcar modified, e se UUID é o formato certo. Tudo negociável sem
mudar a arquitetura.

### 2.3 Render programático com validação (MR 3)

**O que temos:** snapshot imutável do projeto (playlist `.mlt` temporária via
`RenderRequest::process()`, mesmo caminho da GUI), `kdenlive_render` como
processo filho assíncrono, progresso pelo socket local que o RenderServer já
usa, cancelamento, e validação pós-render com ffprobe (streams/duração/
resolução) — "renderizou sem verificar não é resultado". Presets são tratados
como entrada não-confiável: campo que redireciona saída (`target=` etc.) é
recusado nomeando a chave.

**Proposta:** expor isso como API/CLI do próprio Kdenlive (ex.:
`kdenlive --render projeto.kdenlive --preset ... --out ...` com progresso e
exit code honesto), reusando RenderRequest/RenderServer existentes. A parte
de validação ffprobe pode ir como passo opcional.

**Por que upstream aceitaria:** render em lote/CI é pedido recorrente de
usuário avançado; hoje o caminho é GUI ou melt na mão perdendo os presets.

**Risco:** médio. Superfície de CLI nova é compromisso de compatibilidade;
mantenedor pode querer desenho diferente (flags, formato de progresso).
Propor primeiro como discussão (issue) com o comportamento, depois MR.

### 2.4 OTIO headless (MR 4)

**Situação:** o upstream já tem `src/otio/otioexport.cpp`/`otioimport.cpp`,
mas acoplados à GUI (import cria documento novo + `QProgressDialog`; export é
void, só sequência ativa, engole erro). O fork escreveu export/import próprios
headless: export com ids estáveis no `metadata.kdenlive`, import com parser
validado (caps de tamanho/tracks/clips, mídia missing reportada sem falhar
tudo, dry-run com plano).

**Proposta:** não substituir o OTIO upstream de uma vez. Fatiar:
(a) export retornar erro e aceitar sequência arbitrária; (b) import sem
diálogo, com resultado estruturado; (c) ids estáveis no metadata (depende
do MR 2). E **eliminar os três `friend` nos modelos** expondo acessores de
leitura públicos mínimos — friend pra uma tool é exatamente o que um revisor
KDE vai barrar, com razão.

**Risco:** médio. OTIO é área com dono e opinião; alinhar antes de codar.

### 2.5 O servidor MCP em si (MR 5+ — a proposta grande)

**O que é:** `src/mcp/` inteiro — protocolo dual-era (modern 2026-07-28
stateless + legacy 2025-11-25) em JSON-RPC sobre Qt sem SDK de terceiros,
tools compound de leitura/edição transacional (um undo nomeado compartilhado
com a GUI, `dry_run`, `expected_revision`, rollback, confirmação pra
destrutivo), percepção (preview/contact sheet/waveform/QC), render/jobs/
Tasks, OTIO, transcrição via backend que o upstream já tem (whisper/vosk),
permissões (`read-only`/`edit`/`full`, allowed-roots, auditoria), GUI ao vivo
opt-in desligado por padrão via socket local com token, HTTP só loopback.

**Como propor:** nunca como um MR só. Depois dos MRs 1–4 (que já tiraram do
`src/mcp/` tudo que é genérico), o que sobra é o servidor: propor atrás de
`BUILD_MCP` **desligado por padrão** no upstream, em fatias:
(5a) esqueleto: transporte stdio + protocolo + tools de leitura;
(5b) edição transacional; (5c) GUI ao vivo; (5d) percepção/render/OTIO/
transcrição como tools. Cada fatia com harness golden (`tests/mcp/`) e
conformance rodando em CI.

**Argumento central:** edição por agente é o caso de uso; mas o desenho é
"automação com undo e permissão", que é defensável pra qualquer cliente —
não é um backdoor de IA, é uma API com as mesmas garantias da GUI (mesmo
undo stack, confirmação pra destrutivo, desligado por padrão).

**Riscos reais:**
- **Manutenção:** ~24k linhas novas é compromisso que o time upstream pode
  não querer assumir, mesmo com a feature desligada por padrão. Mitigação:
  oferecer manutenção contínua do fork como dono do módulo (CODEOWNERS-like),
  e aceitar que a resposta pode ser "mantenham como fork/plugin".
- **Protocolo jovem:** MCP muda rápido (dual-era já é sintoma). Mitigação:
  conformance oficial em CI nas duas revisões, baseline versionada e honesta.
- **Segurança:** servidor que edita projeto e escreve disco é superfície nova.
  Mitigação: desligado por padrão, loopback+token, allowed-roots, auditoria,
  guia de segurança (`dev-docs/mcp/security.md`) acompanhando a proposta.
- **Licença:** tudo GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL com SPDX,
  JSON-RPC na mão sem SDK — sem dependência nova de licença estranha ao KDE.
  Conferir REUSE.toml/i18n (strings novas precisam passar pelo fluxo de
  tradução ou ficar marcadas como não traduzíveis, decisão do revisor).

## 3. O que fica só no fork

- **Branding/binário `mcplive`** e `serverInfo.name` — decisão separada
  (a13); renomear gera diff gigante e não ajuda a proposta.
- **Prompts** (rough_cut, trailer_from_shots etc.) — conteúdo opinativo de
  workflow, não infraestrutura.
- **Tasks extension e dual-era** enquanto a spec não estabilizar — propor só
  o núcleo estável; o resto amadurece no fork.
- **Tools de percepção/QC/workflows** na forma atual — úteis, mas opinativas;
  se o MR 5 andar, entram depois como fatia própria, não no núcleo.
- **Vídeos-prova das Fases 8–10 e `additions.md`** — transições/efeitos novos
  criados pros vídeos só são propostos se forem genéricos de verdade, um por
  um, com o fallback de compatibilidade documentado. O padrão é ficar no fork.
- **Defaults do fork** (permissão headless `edit`, roots) — upstream, se
  aceitar, provavelmente quer defaults mais conservadores; isso é negociação,
  não bloqueio.

## 4. Ordem e pré-requisitos

1. **Antes de qualquer MR:** fechar a auditoria de carry de `kdenlive:mcp_id`
   (a15), conformance sem baseline vergonhosa nas duas eras (a01/a02),
   fuzzing de JSON-RPC/argumentos (a03/a04) — propor com esses buracos
   abertos queima credibilidade na primeira revisão.
2. **MR 1** save headless → **MR 2** ids estáveis → **MR 3** render CLI
   (discussão antes) → **MR 4** OTIO headless (sem os `friend`).
3. **Discussão pública** (issue/ML do Kdenlive) sobre MCP embutido, com os
   MRs 1–4 como prova de boa-fé e o harness/conformance como evidência.
4. **MR 5 em fatias**, `BUILD_MCP` off por padrão, dono do módulo declarado.

Cada MR: testes no padrão do upstream (ctest), SPDX/REUSE, sem string de UI
nova sem passar por i18n, e descrição que explica o problema sem mencionar
"agente de IA" onde o problema é genérico (save/ids/render/OTIO são).

## 5. Se upstream disser não

O fork continua viável: módulo aditivo, rebase barato, arquivo `.kdenlive`
compatível com upstream (regra provada nas Fases 8–10). Os MRs 1–4, mesmo
recusados como código, viram documentação do porquê o fork existe. A pior
saída não é "não" — é propor grande demais, cedo demais, e fechar a porta
pros MRs pequenos. Por isso a ordem acima.
