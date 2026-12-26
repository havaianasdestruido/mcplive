<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Spike — save headless (Fase 0, agente A4)

Base: `master` @ `1814c8f`. Método: leitura sistemática do grafo de chamadas de
save (`ProjectManager`, `KdenliveDoc`, `Bin`, `Core`) com `file:line`.
**Nada foi compilado nem executado** (sem Qt 6.10/KF6/MLT nesta máquina, conforme
o protocolo da Fase 0): as conclusões são de análise estática. Onde digo
"crasha", é desreferência de ponteiro nulo/não inicializado no caminho, não
teste rodado.

## TL;DR / veredito

**Não, o save headless não funciona hoje** pela API pública
(`ProjectManager::saveFile()` / `saveFileAs(path)`): a primeira linha útil já
desreferencia o monitor, que é nulo sem GUI, e há mais ~15 toques sem guarda em
`window()`/`bin()`/ações de menu/diálogos no caminho. **Mas a parte difícil já
funciona**: serializar o documento (`projectSceneList()` →
`ProjectItemModel::sceneList()`) é headless-safe e já é exercitada sem GUI
pelos testes via `testSaveFileAs()`. O que falta é separar o *núcleo de escrita*
das *cerimônias de GUI* (título da janela, recentes, notificação, thumbnails,
layout, notas) e transformar diálogo modal em erro retornado.

Refactor recomendado (§5): extrair um núcleo
`ProjectManager::writeProjectFile(path, options, error)` compartilhado, com
`saveFileAs(path)` virando wrapper GUI e um novo
`saveHeadless(path, overwrite, error)` para o MCP. Estimativa: ~150–250 linhas
movidas/alteradas em 4 arquivos, sem mudança de formato. Guardas espalhadas
(opção A) também funcionam, mas deixam a função GUI como dona do caminho
headless — a próxima feature de GUI quebra o headless de novo, em silêncio.

Dois achados que importam tanto quanto o crash:

1. **Perda silenciosa de dados do usuário** se o save headless for feito do
   jeito ingênuo: notas do documento (`kdenlive:documentnotes`), layout de
   docks, sequências abertas, pastas expandidas do bin e bins extras só vivem
   em widgets e são reescritos a partir deles no save. Sem GUI, ou crasha, ou
   grava vazio por cima. Notas são conteúdo do usuário, não cosmético (§4).
2. **O headless nem adquire o lock do projeto** (`doOpenFileHeadless` não chama
   `checkProjectLock`/`updateProjectLock`): hoje um processo headless e a GUI
   podem abrir o mesmo `.kdenlive` e o último a salvar ganha, sem aviso. Para
   o MCP isso precisa de política explícita (§6), não é detalhe do save.

---

## 1. Como o headless chega até aqui

- `src/main.cpp:475` (`--verify-file`) e `src/main.cpp:518` (`--render`):
  `Core::build(packageType, true)` + `pCore->initHeadless(app.url)`.
- `Core::initHeadless` (`src/core.cpp:375-386`): constrói MLT, cria
  `ProjectManager`, chama `slotLoadHeadless` síncrono. **Não** cria
  `MainWindow`, `Bin`, `MonitorManager` nem `MixerManager` — esses só nascem
  em `Core::initGUI` (`src/core.cpp:402` window, `:424` bin, `:439` monitor,
  `:689` mixer). Logo, headless:
  - `pCore->window()` → `nullptr` (`src/core.cpp:964-967`, retorna `m_mainWindow`);
  - `pCore->bin()` → `nullptr` (guardado, `src/core.cpp:1019-1025`);
  - `pCore->monitorManager()` → `nullptr` (`src/core.cpp:974-977`);
  - `pCore->mixer()` → `nullptr` (`src/core.cpp:1074-1077`);
  - `pCore->guiReady()` → `false` (`src/core.cpp:2376-2379`) — já existe o
    predicado certo para ramificar; o caminho de save simplesmente não o usa.
- `ProjectManager::init()` (`src/project/projectmanager.cpp:128-157`), que cria
  as ações de menu (`m_fileRevert`, `m_recentFilesAction`) e conecta o timer de
  autosave, **só é chamado no caminho GUI**. Pior: `m_fileRevert` e
  `m_recentFilesAction` nem têm inicializador no header
  (`src/project/projectmanager.h`, membros `QAction *m_fileRevert;` /
  `KRecentFilesAction *m_recentFilesAction;` sem `{nullptr}`) e o construtor
  (`projectmanager.cpp:80-88`) só inicializa `m_activeTimelineModel` e
  `m_notesPlugin`. Headless, esses dois ponteiros têm valor indeterminado —
  desreferenciar é UB, não só null-deref.
- `doOpenFileHeadless` (`projectmanager.cpp:1259-1302`) abre o documento,
  reconstrói timelines e define a ativa via `testSetActiveTimeline`. Não
  adquire lock, não cria `m_autosave`, não chama `init()`. Ou seja: o estado
  pós-`initHeadless` é "documento aberto e editável no modelo, zero
  infraestrutura de sessão GUI" — exatamente o que o MCP headless quer, desde
  que o save não presuma a infraestrutura que falta.

## 2. O grafo de save e onde ele quebra sem GUI

Ordem real de uma chamada `saveFile()` → `saveFileAs(url)` headless, com o
primeiro crash no topo. Severidades: **CRASH** (null/UB), **TRAVA** (diálogo
modal sem usuário), **PERDA** (grava vazio/errado em silêncio),
**COSMÉTICO** (pode pular sem dano).

| # | Onde | O quê | Sem GUI |
|---|---|---|---|
| 1 | `projectmanager.cpp:530` `saveFileAs(path)` | `pCore->monitorManager()->pauseActiveMonitor()` | **CRASH** — primeiro toque, incondicional |
| 2 | `projectmanager.cpp:537` | `pCore->window()->updateProjectPath(...)` se o caminho mudou | **CRASH** em save-as |
| 3 | `projectmanager.cpp:542` | `pCore->bin()->updateSequenceClip(...)` se thumb da sequência precisa refresh | **CRASH** condicional (é lógica de modelo presa no widget `Bin`, ver §5.3) |
| 4 | `projectmanager.cpp:546` → `prepareSave()` `:1531-1542` | ver linhas 5–8 | **CRASH/PERDA** |
| 5 | `projectmanager.cpp:1534` | `pCore->bin()->saveFolderState()` | **CRASH** (e o estado — pastas expandidas/zoom/bins extras, `src/bin/bin.cpp:6785-6805` — se perde se só pular) |
| 6 | `projectmanager.cpp:1535` → `documentNotes()` `:1508-1516` | `m_notesPlugin->widget()->toPlainText()`; `m_notesPlugin` é `nullptr` headless (só nasce em `buildNotesWidget`, `:159-162`) | **CRASH**; e guardar com `return {}` vira **PERDA** das notas (§4) |
| 7 | `projectmanager.cpp:1537` | `pCore->window()->openedSequences()` | **CRASH** |
| 8 | `projectmanager.cpp:1539-1541` | `KDDockWidgets::LayoutSaver::serializeLayout()` sem docks | Provavelmente serializa vazio → **PERDA** do layout salvo (não verificado; tratar como perda) |
| 9 | `projectmanager.cpp:557` → `KdenliveDoc::updateWorkFilesBeforeSave` (`src/doc/kdenlivedoc.cpp:1102-1167`) | `pCore->bin()->moveTimeWarpToFolder(...)` em `kdenlivedoc.cpp:1166`; diálogo se backup de legenda falhar, `kdenlivedoc.cpp:1124` | **CRASH** (função é lógica de modelo pura, §5.3) + **TRAVA** condicional |
| 10 | `projectmanager.cpp:558` | `projectItemModel()->ensureRelativeTitlerPaths()` | OK — modelo |
| 11 | `projectmanager.cpp:559` → `projectSceneList()` `:1446-1491` | monitor/window/mixer **todos guardados** (`:1450-1464`, `:1467`, `:1478-1489`) | **OK — já headless-safe** (é o caminho do `--render`) |
| 12 | `projectmanager.cpp:567` → `updateWorkFilesAfterSave` (`kdenlivedoc.cpp:1169-1183`) | `pCore->bin()->moveTimeWarpToFolder(...)` em `kdenlivedoc.cpp:1182` | **CRASH** |
| 13 | `projectmanager.cpp:568` → `KdenliveDoc::saveSceneList` (`kdenlivedoc.cpp:760-826`) | `KMessageBox::error/information(QApplication::activeWindow(), ...)` em `:765`, `:799`, `:805`, `:813`, `:818`; backup de versão em `:774-776` → `backupLastSavedVersion` (`:1524-1544`, diálogo em `:1541`); `QSaveFile` atômico em `:810-820` | Escrita em si OK; **TRAVA** em qualquer erro e no aviso de projeto upgraded/modificado (`:777-808`) — diálogo modal com `activeWindow()==nullptr` em processo sem usuário |
| 14 | `projectmanager.cpp:578` | `pCore->window()->getCurrentTimeline()->controller()->getThumbKeys()` + `ThumbnailCache::saveCachedThumbs` `:586` | **CRASH** (thumbnail de timeline é cosmético/cache) |
| 15 | `projectmanager.cpp:587` | `pCore->bin()->saveSequenceAudioThumb()` | **CRASH** (cache de waveform; lógica é de modelo, `bin.cpp:7389-7401`) |
| 16 | `projectmanager.cpp:604-615` | cria/atualiza `m_autosave`, `updateProjectLock()` `:612`, `pCore->window()->setWindowTitle` `:613`, `setModified(false)` `:614` | Lock/autosave OK e desejáveis; **CRASH** no título |
| 17 | `projectmanager.cpp:569`, `:616` | `KNotification::event(...)` erro/sucesso | Provavelmente inócuo headless, mas é ruído de desktop vindo de um servidor MCP — pular |
| 18 | `projectmanager.cpp:618-622` | `m_recentFilesAction->addUrl`, `KRecentDirs::add`, `saveRecentFiles()` (`:669-674` desreferencia `m_recentFilesAction`) | **UB** (ponteiro não inicializado) + efeito colateral indesejado: agente sujando "recentes" do usuário |
| 19 | `projectmanager.cpp:624-625` | `m_fileRevert->setEnabled(true)`, `pCore->window()->m_undoView->stack()->setClean()` | **UB/CRASH**; o `setClean` certo é no `m_project->commandStack()` |
| 20 | `projectmanager.cpp:626-665` | se storage é `StoreWithProjectFile` e a pasta mudou: `KMessageBox::warningContinueCancel` perguntando se move os temporários + diálogos de erro | **TRAVA** em save-as para outra pasta; política headless precisa ser "não mover, avisar no retorno" (§6) |
| 21 | `saveFile()` `:718-734` | se URL vazia → `saveFileAs()` sem argumento = `getSavePath()` → `QFileDialog` (`:676-696`); após salvar, `m_project->m_autosave->resize(0)` `:731` sem checar nulo | **TRAVA** em projeto novo sem caminho; **CRASH** potencial se `m_autosave` for nulo (headless ele é nulo até o primeiro save criar — e o save crasha antes) |
| 22 | `slotAutoSave()` `:1413-1444` | `pCore->window()->m_commandStack->...` `:1419`, `prepareSave()` `:1427` | **CRASH** — mas o timer nem é conectado headless (`init()` não roda), então hoje é inalcançável; vira alcançável se alguém "consertar" o autosave headless sem olhar isto |
| 23 | `closeCurrentDocument()` `:424-523` | já ramifica com `guiConstructed = pCore->window() != nullptr` (`:427`) | **OK** com `saveChanges=false` (é o que `--verify-file`/`--render` usam); com `saveChanges=true` e documento modificado, diálogo em `:442` → **TRAVA** |

Resumo da ópera: **serialização pronta, cerimônia quebrada**. Dos ~23 pontos,
só 3 são lógica de verdade que precisa continuar rodando headless (atualizar
propriedades da sequência-clip #3, mover timewarp #9/#12, backup #13); o resto
é GUI pulável ou diálogo que precisa virar erro.

## 3. O que já funciona (a prova)

`ProjectManager::testSaveFileAs()` (`projectmanager.cpp:390-422`, declarado em
`projectmanager.h` como "only for tests") é um save headless mínimo que já
existe e roda na suíte Catch2 sem GUI (`tests/filetest.cpp:103,472,538`,
`tests/nestingtest.cpp`, `tests/sequencetest.cpp`): grava propriedades do
documento, chama `projectItemModel()->sceneList(...)` direto e escreve com
`QSaveFile`. Isso prova que modelo + serialização + escrita atômica não
dependem de widget nenhum.

Mas ele **não** serve como save de produção do MCP, porque pula justamente as
garantias que um usuário espera de "salvar":

- não passa por `saveSceneList()` → sem validação de cena corrompida
  (`xmlSceneList`, `kdenlivedoc.cpp:681-758`), sem backup da versão anterior,
  sem backup `_backupN` de projeto upgraded;
- não chama `updateWorkFilesBefore/AfterSave` → legendas `.ass` e produtores
  timewarp não são sincronizados para a pasta nova (save-as quebra legenda);
- não atualiza URL do documento, `setModified(false)`, lock, autosave;
- escreve `opensequences`/`activetimeline` com a UUID do documento, ignorando
  a sequência ativa real;
- perde notas/layout/estado do bin do mesmo jeito (§4).

Uso correto dele no plano: **evidência de viabilidade e base dos testes**, não
atalho. Inclusive vale aposentar o `testSaveFileAs` depois que existir
`saveHeadless` de verdade, migrando os testes para a API real (pedido de
integração, §8).

## 4. Perda silenciosa: o que só vive em widget

A `BinPlaylist` (`src/bin/binplaylist.cpp:135-169`) é reconstruída do zero a
cada carga; propriedades de GUI só entram no XML porque `prepareSave()`/
`Bin::saveFolderState()` as escrevem a partir dos widgets na hora de salvar.
Na carga headless, elas são lidas e descartadas:

| Propriedade | Onde vive na GUI | Na carga headless | Se salvar headless sem preservar |
|---|---|---|---|
| `kdenlive:documentnotes` (+version) | `NotesPlugin` widget; lida em `projectitemmodel.cpp:1465-1466`, entregue via `setDocumentNotes` (`projectmanager.cpp:1493-1506`, guardado por `m_notesPlugin`) | lida e **descartada** | **notas do usuário apagadas** |
| `kdenlive:docproperties.layout` | docks KDDockWidgets; na carga, `loadDocumentProperties` emite `loadLayoutFromData` e **limpa o valor** sem guardar (`kdenlivedoc.cpp`, trecho "Restore Layout" em `loadDocumentProperties`) | descartada | layout de docks resetado ao reabrir na GUI |
| `kdenlive:docproperties.opensequences` / `activetimeline` | abas da janela | guardadas em `m_documentProperties` (são `docproperties.*`) e relidas por `doOpenFileHeadless` | preservadas se `prepareSave` não sobrescrever com lixo; `activetimeline` deve ser atualizado da sequência ativa real |
| `kdenlive:expandedFolders`, `kdenlive:binZoom`, `kdenlive:extraBins` | view do bin (`bin.cpp:6785-6805`); lidas em `projectitemmodel.cpp:1439-1440` | lidas e descartadas (extraBins só com window) | estado visual do bin resetado |

Correção mínima e honesta: **guardar o que foi lido e reemitir no save quando
não houver widget**. Concretamente, um mapa `m_preservedGuiProperties` no
`KdenliveDoc` (ou no `ProjectManager`) preenchido na carga quando
`!pCore->window()` — notas, layout, expandedFolders, binZoom, extraBins — e
`prepareSave` escrevendo widget-se-houver, senão o valor preservado. Sem isso,
qualquer save headless é destrutivo de um jeito que o usuário só descobre ao
reabrir o projeto na GUI. Isso vale também para o `testSaveFileAs` de hoje.


## 5. Opções de refactor

### Opção A — guardas espalhadas (menor diff, pior desenho)

Envolver cada toque da tabela do §2 em `if (pCore->window())` /
`if (pCore->bin())` / `if (m_recentFilesAction)` etc., inicializar os dois
ponteiros do header e trocar diálogos por `qCWarning` quando headless.
~40 linhas em 3 arquivos. Funciona, mas: a função de GUI continua dona do
caminho headless; cada feature nova de save precisa lembrar do headless; e as
perdas do §4 continuam se ninguém tratar a preservação separadamente.
Aceitável como *primeiro passo* se houver pressa, não como estado final.

### Opção B — extrair o núcleo de escrita (recomendada)

Separar `saveFileAs(path)` em núcleo + cerimônia:

- `bool ProjectManager::writeProjectFile(const QString &path, bool saveOverExistingFile, bool saveACopy, bool interactive, QString *error)`
  — tudo que é documento: parar autosave, `lastsavefolder`, `prepareSave`
  (versão núcleo), `updateWorkFilesBeforeSave`, integridade, titler paths,
  `projectSceneList`, replacement pattern, `updateWorkFilesAfterSave`,
  `saveSceneList(..., interactive, error)`, URL/`setModified`/autosave-file/
  lock/`commandStack()->setClean()`. Nenhum widget, nenhum diálogo: erro volta
  por `error` e o chamador decide como mostrar.
- `saveFileAs(path)` (GUI) = pausar monitor + `writeProjectFile(interactive=true)`
  + cerimônia (título, recentes, notificação, thumbnails, pergunta de mover
  temporários).
- `bool ProjectManager::saveHeadless(const QString &path, bool overwrite, QString *error = nullptr)`
  = valida projeto/timeline ativa e chama `writeProjectFile(interactive=false)`.
  É a API que a tool `project` do MCP consome; erro estruturado vira erro de
  tool acionável, sem diálogo no meio.
- `prepareSave()` ganha parâmetro ou é dividida: núcleo grava propriedades do
  documento + `activetimeline` da sequência ativa real; parte GUI grava
  notas/layout/opensequences a partir dos widgets; sem GUI, reemite o
  preservado (§4).

### Opção C — promover `testSaveFileAs` a save oficial

Rejeitada pelos motivos do §3: perde backup, validação, legendas/timewarp,
lock e estado. Só faria sentido se "salvar" no MCP fosse definido como
"exportar XML", o que não é.

### 5.1 Patch sugerido (ilustrativo, não compilado)

Diff mínimo da opção B, só nos pontos que mudam de comportamento. Nomes e
assinaturas são proposta para o integrador; o restante de `saveFileAs` move
para `writeProjectFile` sem alteração de lógica.

```diff
--- a/src/project/projectmanager.h
+++ b/src/project/projectmanager.h
@@
     bool saveFileAs(const QString &outputFileName, bool saveOverExistingFile = true, bool saveACopy = false);
+
+    /** @brief Save without any GUI interaction (MCP headless, tests).
+     *  Never opens a dialog; on failure returns false and fills @p error.
+     *  @p overwrite=false refuses to replace an existing file. */
+    bool saveHeadless(const QString &outputFileName, bool overwrite = true, QString *error = nullptr);

     /** @brief Close currently opened document. ... */
     bool closeCurrentDocument(bool saveChanges = true, bool quit = false);
@@
-    QAction *m_fileRevert;
-    KRecentFilesAction *m_recentFilesAction;
+    QAction *m_fileRevert{nullptr};
+    KRecentFilesAction *m_recentFilesAction{nullptr};
+
+    /** Core of saveFileAs(): document + file only, no widgets/dialogs.
+     *  With @p interactive=false, every former dialog becomes *error. */
+    bool writeProjectFile(const QString &outputFileName, bool saveOverExistingFile, bool saveACopy, bool interactive, QString *error);
```

```diff
--- a/src/project/projectmanager.cpp
+++ b/src/project/projectmanager.cpp
@@
-bool ProjectManager::saveFileAs(const QString &outputFileName, bool saveOverExistingFile, bool saveACopy)
+bool ProjectManager::saveHeadless(const QString &outputFileName, bool overwrite, QString *error)
+{
+    if (!m_project || !m_activeTimelineModel) {
+        if (error) {
+            *error = i18n("No project is open.");
+        }
+        return false;
+    }
+    if (!overwrite && QFileInfo::exists(outputFileName)) {
+        if (error) {
+            *error = i18n("File already exists: %1", outputFileName);
+        }
+        return false;
+    }
+    return writeProjectFile(outputFileName, overwrite, false, false, error);
+}
+
+bool ProjectManager::writeProjectFile(const QString &outputFileName, bool saveOverExistingFile, bool saveACopy, bool interactive, QString *error)
 {
     // Disable autosave while saving
     m_autoSaveTimer.stop();
     m_autoSaveChangeCount = 0;
-    pCore->monitorManager()->pauseActiveMonitor();
+    if (interactive) {
+        pCore->monitorManager()->pauseActiveMonitor();
+    }
     auto previousStorageInfo = m_project->projectTempFolder();

     // Sync document properties
     QString lastDocumentSavePath = m_project->getDocumentProperty(QStringLiteral("lastsavefolder"));
-    if (!saveACopy && outputFileName != m_project->url().toLocalFile()) {
+    if (interactive && !saveACopy && outputFileName != m_project->url().toLocalFile()) {
         // Project filename changed
         pCore->window()->updateProjectPath(outputFileName);
     }
     // If current sequence was modified and is used in another sequence, ensure to sync it
     const QUuid activeUuid = m_activeTimelineModel->uuid();
     if (m_project->sequenceThumbRequiresRefresh(activeUuid)) {
-        pCore->bin()->updateSequenceClip(activeUuid, m_activeTimelineModel->durations(), -1);
+        // Model logic, was Bin::updateSequenceClip(); see spike §5.3
+        pCore->projectItemModel()->updateSequenceClip(activeUuid, m_activeTimelineModel->durations());
     }
     ...
-    if (!m_project->saveSceneList(outputFileName, scene, saveOverExistingFile, timeStamp)) {
-        KNotification::event(...);
+    QString saveError;
+    if (!m_project->saveSceneList(outputFileName, scene, saveOverExistingFile, timeStamp, interactive, &saveError)) {
+        if (error) {
+            *error = saveError;
+        }
+        if (interactive) {
+            KNotification::event(...);
+        }
         ...
         return false;
     }
-    // Save timeline thumbnails
-    std::unordered_map<QString, std::vector<int>> thumbKeys = pCore->window()->getCurrentTimeline()->controller()->getThumbKeys();
-    ...
-    pCore->bin()->saveSequenceAudioThumb();
+    if (interactive) {
+        // Save timeline thumbnails (cache only; skipped headless)
+        std::unordered_map<QString, std::vector<int>> thumbKeys = pCore->window()->getCurrentTimeline()->controller()->getThumbKeys();
+        ...
+        pCore->projectItemModel()->saveSequenceAudioThumbs();
+    }
     ...
         updateProjectLock();
-        pCore->window()->setWindowTitle(m_project->description());
+        if (interactive) {
+            pCore->window()->setWindowTitle(m_project->description());
+        }
         m_project->setModified(false);
     }
-    KNotification::event(QStringLiteral("SaveSuccess"), ...);
-    m_recentFilesAction->addUrl(url);
-    KRecentDirs::add(...);
-    saveRecentFiles();
+    if (interactive) {
+        KNotification::event(QStringLiteral("SaveSuccess"), ...);
+        m_recentFilesAction->addUrl(url);
+        KRecentDirs::add(...);
+        saveRecentFiles();
+    }
     ...
     if (!saveACopy) {
-        m_fileRevert->setEnabled(true);
-        pCore->window()->m_undoView->stack()->setClean();
-        if (previousStorageInfo.second == StoreWithProjectFile) {
+        if (m_fileRevert) {
+            m_fileRevert->setEnabled(true);
+        }
+        m_project->commandStack()->setClean();
+        if (interactive && previousStorageInfo.second == StoreWithProjectFile) {
             ... // pergunta de mover temporários continua só na GUI;
                 // headless: não move, e o retorno avisa (ver §6)
         }
     }
     return true;
 }
+
+bool ProjectManager::saveFileAs(const QString &outputFileName, bool saveOverExistingFile, bool saveACopy)
+{
+    QString error;
+    return writeProjectFile(outputFileName, saveOverExistingFile, saveACopy, true, &error);
+}
```

```diff
--- a/src/project/projectmanager.cpp  (prepareSave / documentNotes)
+++ b/src/project/projectmanager.cpp
@@
 QString ProjectManager::documentNotes() const
 {
+    if (!m_notesPlugin) {
+        // Headless: re-emit what was loaded instead of erasing the notes
+        return m_project ? m_project->preservedGuiProperty(QStringLiteral("kdenlive:documentnotes")) : QString();
+    }
     QString text = m_notesPlugin->widget()->toPlainText().simplified();
     ...
 }

 void ProjectManager::prepareSave()
 {
     pCore->projectItemModel()->saveDocumentProperties(pCore->currentDoc()->documentProperties(), m_project->metadata());
-    pCore->bin()->saveFolderState();
+    if (pCore->bin()) {
+        pCore->bin()->saveFolderState();
+    } else {
+        // Re-emit expandedFolders/binZoom/extraBins captured at load (§4)
+        m_project->restorePreservedBinProperties(pCore->projectItemModel());
+    }
     pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:documentnotes"), documentNotes());
     pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:documentnotesversion"), QStringLiteral("2"));
-    pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.opensequences"), pCore->window()->openedSequences().join(QLatin1Char(';')));
+    if (pCore->window()) {
+        pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.opensequences"), pCore->window()->openedSequences().join(QLatin1Char(';')));
+        KDDockWidgets::LayoutSaver dockLayout(KDDockWidgets::RestoreOption_AbsoluteFloatingDockWindows);
+        pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.layout"), QString(dockLayout.serializeLayout()));
+    } else if (m_project->hasPreservedGuiProperty(QStringLiteral("kdenlive:docproperties.layout"))) {
+        pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.layout"),
+                                                m_project->preservedGuiProperty(QStringLiteral("kdenlive:docproperties.layout")));
+    }
+    // opensequences headless: keep the loaded value already in
+    // documentProperties(); activetimeline always from the real model:
     pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.activetimeline"), m_activeTimelineModel->uuid().toString());
-    KDDockWidgets::LayoutSaver dockLayout(KDDockWidgets::RestoreOption_AbsoluteFloatingDockWindows);
-    pCore->projectItemModel()->saveProperty(QStringLiteral("kdenlive:docproperties.layout"), QString(dockLayout.serializeLayout()));
 }
```

```diff
--- a/src/doc/kdenlivedoc.cpp  (diálogo -> erro; bin -> modelo)
+++ b/src/doc/kdenlivedoc.cpp
@@
-bool KdenliveDoc::saveSceneList(const QString &path, const QString &scene, bool saveOverExistingFile, const QString &backupTimeStamp)
+bool KdenliveDoc::saveSceneList(const QString &path, const QString &scene, bool saveOverExistingFile, const QString &backupTimeStamp,
+                                bool interactive, QString *error)
 {
     QDomDocument sceneList = xmlSceneList(scene);
     if (sceneList.isNull()) {
-        KMessageBox::error(QApplication::activeWindow(), i18n("Cannot write to file %1, scene list is corrupted.", path));
+        const QString message = i18n("Cannot write to file %1, scene list is corrupted.", path);
+        if (interactive) {
+            KMessageBox::error(QApplication::activeWindow(), message);
+        } else if (error) {
+            *error = message;
+        }
         return false;
     }
     ... // idem nos outros 4 KMessageBox desta função e em
         // backupLastSavedVersion()/updateWorkFilesBeforeSave():
         // interactive ? diálogo : *error/qCWarning, nunca modal headless
@@
-    pCore->bin()->moveTimeWarpToFolder(sequenceFolder, true);
+    pCore->projectItemModel()->moveTimeWarpToFolder(sequenceFolder, true);
@@
-    pCore->bin()->moveTimeWarpToFolder(sequenceFolder, false);
+    pCore->projectItemModel()->moveTimeWarpToFolder(sequenceFolder, false);
```

E os três movimentos de lógica widget→modelo (são cópias quase literais, os
corpos atuais já só usam modelo):

- `Bin::moveTimeWarpToFolder` (`src/bin/bin.cpp:7445-7451`) →
  `ProjectItemModel::moveTimeWarpToFolder` (itera
  `getRootFolder()->childClips()` e chama `copyTimeWarpProducers`).
- `Bin::updateSequenceClip` (`bin.cpp:7305-7329`, parte sem `pos`) →
  `ProjectItemModel::updateSequenceClip(uuid, durations)`.
- `Bin::saveSequenceAudioThumb` (`bin.cpp:7389-7401`) →
  `ProjectItemModel::saveSequenceAudioThumbs()` (opcional headless; é cache).

`saveFile()` também precisa de dois guardas mesmo na opção B, porque a tool
`project save` pode chamá-lo: URL vazia headless deve retornar erro pedindo
caminho (não abrir `QFileDialog`), e `m_autosave->resize(0)`
(`projectmanager.cpp:731`) deve checar nulo.

### 5.2 O que explicitamente não fazer

- Não criar `MainWindow`/`Bin` escondidos para "fazer o save funcionar":
  arrasta monitor, docks, QML e single-instance para dentro do servidor MCP.
- Não salvar via XML editado na mão nem via `testSaveFileAs` em produção (§3).
- Não tratar `KMessageBox` com `activeWindow()==nullptr` como seguro: em
  processo headless/offscreen é modal sem usuário — trava, não erra.

## 6. Riscos e políticas a decidir

| Tema | Situação hoje | Política recomendada p/ MCP |
|---|---|---|
| **Lock do projeto** | GUI adquire `QLockFile` `<projeto>.lock` (`checkProjectLock` `projectmanager.cpp:2688-2720`, diálogo se ocupado; `updateProjectLock` `:2722-2742`); headless **não adquire nem checa** | `initHeadless`/abertura MCP tenta o lock; se ocupado, recusa abrir para escrita (erro `project_locked` com pid/host do dono) ou abre cópia — nunca os dois escrevendo. `saveHeadless` chama `updateProjectLock()` como o GUI já faz |
| **Autosave** | Timer só existe com `init()` GUI; `m_autosave` só é criado no primeiro save ou na abertura GUI; `slotAutoSave` crasharia headless (§2 #22) | Não ligar autosave no processo MCP v1: quem salva é a tool, explicitamente, e snapshot/undo cobrem o resto. Se um dia ligar, primeiro consertar `slotAutoSave`/`prepareSave` e usar arquivo de autosave próprio para não disputar com a GUI |
| **Backup** | `saveSceneList` faz backup timestamped em `AppDataLocation/.backup` + `_backupN.kdenlive` visível se o projeto foi upgraded/modificado, com diálogo | Manter os dois backups headless (são proteção, não cerimônia); trocar o diálogo por campo no retorno da tool (`backup_created: caminho`). `cleanupBackupFiles` roda em thread (`QtConcurrent`, `kdenlivedoc.cpp:821`) — ok headless |
| **Thumbnail/preview** | Thumb de timeline (`getThumbKeys`), waveform de sequência e `saveTimelinePreview` (sinal p/ `TimelineTabs`, `src/timeline2/view/timelinetabs.cpp:58,612`) são cache/preview de GUI | Pular headless sem culpa; a GUI regenera ao abrir. Não confundir com `preview_frame` do MCP, que é render de frame sob demanda |
| **Layout/notas/estado do bin** | §4 | Preservar e reemitir; teste de round-trip cobrindo notas é obrigatório |
| **Storage `StoreWithProjectFile` + save-as p/ outra pasta** | GUI pergunta se move `cachefiles/` e recarrega (`projectmanager.cpp:626-665`) | Headless: **não mover**; salvar, manter temporários onde estão e avisar no retorno (`storage_not_moved`). Mover pasta de cache por decisão de agente é destrutivo demais para ser implícito |
| **Recentes/notificação/título** | Efeitos colaterais de desktop no save GUI | Só GUI. Agente não suja recentes nem dispara notificação do sistema |
| **Projeto novo headless** | `initHeadless({})` não cria documento; `newFile()` é GUI (`projectmanager.cpp:166+`, diálogo de perfil, `m_fileRevert`, monitor) | Fora do escopo deste spike, mas a tool `project new` da Fase 2 precisa de um `newFileHeadless(profile, tracks)` análogo — registrar como dependência, não descobrir na Fase 2 |
| **Fechar com alterações** | `closeCurrentDocument(saveChanges=true)` pergunta via diálogo | MCP fecha sempre com decisão explícita da tool (`save`/`discard`), nunca `saveChanges=true` implícito |

## 7. Plano de teste round-trip

Sem build nesta máquina, isto é o plano para quando houver toolchain
(Fase 0/A8). Nenhum passo abaixo foi executado neste spike.

### 7.1 Manual, com binário construído

```bash
# 1. Headless salva uma cópia (via teste Catch2 ou CLI de debug da Fase 2;
#    na Fase 0, via test case chamando saveHeadless)
QT_QPA_PLATFORM=offscreen ./kdenlive --verify-file projeto.kdenlive   # baseline
#    ... saveHeadless("projeto-copia.kdenlive") ...
QT_QPA_PLATFORM=offscreen ./kdenlive --verify-file projeto-copia.kdenlive
#    esperado: exit 0, "SUCCESS: Project file is valid" (checkConsistency)
# 2. Abrir projeto-copia.kdenlive na GUI: timeline, bin, notas, layout,
#    sequências abertas e ativa iguais ao original; sem diálogo de
#    "projeto modificado/upgraded" espúrio; Ctrl+Z não desfaz o save.
# 3. Render headless da cópia e comparar duração/streams com o original.
```

### 7.2 Casos automatizados (Catch2, padrão `tests/filetest.cpp`)

Um `tests/mcpsavetest.cpp` (dono: quem integrar; não editei `tests/`):

1. Abrir fixture → `saveHeadless` mesmo caminho → reabrir →
   `checkConsistency()` + clips/tracks/efeitos/legendas iguais.
2. Save-as para outra pasta com legenda e clip timewarp → arquivos `.ass`/
   timewarp acompanham; reabrir da pasta nova funciona.
3. Projeto com notas + layout + pastas expandidas → save headless → XML contém
   `documentnotes`/layout/expandedFolders idênticos (regressão do §4).
4. `overwrite=false` sobre arquivo existente → `false` + erro, arquivo intacto.
5. Caminho não gravável / pasta inexistente → `false` + erro, sem diálogo,
   documento continua `isModified()`.
6. Cena corrompida (forçar via modelo quebrado ou mock) → recusa salvar,
   arquivo anterior intacto (o `QSaveFile` + validação já garantem; travar em teste).
7. Projeto upgraded (fixture de versão antiga) → backup `_backupN` criado e
   reportado, sem diálogo.
8. Lock: segurar `<projeto>.lock` em outro processo → abertura/save headless
   recusa com erro de lock; liberar → funciona.
9. Save GUI continua igual: suíte existente (`filetest`, `documenttest`,
   `sequencetest`, `nestingtest`) verde, idealmente migrada de
   `testSaveFileAs` para `saveHeadless`.
10. `isModified()`/`commandStack()->isClean()` coerentes depois do save
    headless; undo após save volta a marcar modificado.

## 8. Decisão recomendada para o PLAN.md

1. **Fase 0 (spike) está respondida**: save headless não existe, mas é
   refactor pequeno e conhecido (opção B), não risco de projeto. Manter na
   Fase 0 só o spike; a implementação entra na **Fase 2** junto das tools de
   escrita, como primeiro item — sem ela, `project save` não existe.
2. Registrar no PLAN.md §9/Fase 2 o contrato:
   `ProjectManager::saveHeadless(path, overwrite, error)` — sem diálogo,
   erro retornado, backup mantido e reportado, notas/layout preservados,
   lock respeitado, sem efeitos de desktop (recentes/notificação).
3. Registrar as dependências vizinhas descobertas aqui: lock na abertura
   headless, `newFileHeadless` para `project new`, e preservação de
   propriedades de GUI (§4) como requisito, não melhoria opcional.
4. Aposentar `testSaveFileAs` migrando os testes para a API real quando ela
   existir — teste que salva por caminho diferente do produto não protege o
   produto.

### Pedidos de integração (fora da minha posse de arquivos)

- `src/project/projectmanager.{h,cpp}`, `src/doc/kdenlivedoc.{h,cpp}`,
  `src/bin/projectitemmodel.{h,cpp}`, `src/bin/bin.{h,cpp}`: patch do §5.1.
- `tests/`: novo caso de save headless + migração de `testSaveFileAs` (§7.2).
- `PLAN.md`: itens do §8 (só o agente principal edita).
