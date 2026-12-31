<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Fase 14 — download de modelos de IA e dependências Python

Documento de desenho e aceite da Fase 14 do `PLAN.md` ("Downloads de
modelos de IA e dependências Python"): auditar o fluxo atual, arrumar
download/instalação (progresso honesto, retomada, erro que ensina a
correção, GUI sem travar) e expor estado/download via MCP reusando jobs.

**Estado:** desenho, não implementação. A seção 1 descreve o código como
ele está neste repo (referências `arquivo:linha`); as seções 2–5 são o
alvo. Nada aqui afirma que o alvo já existe — onde o texto diz "deve",
é requisito da fase. Aceite do PLAN: baixar modelo de transcrição e
deps Python do zero no Windows (e Linux/macOS) sem gambiarra manual;
falha simulada retoma ou ensina o passo.

## 1. Fluxo atual (código real)

Não há um sistema único de modelos. Há quatro mecanismos de download e
um instalador de dependências Python compartilhado, cada um com seu
catálogo, pasta, progresso e tratamento de erro.

### 1.1 Dependências Python: venv + `checkpackages.py`

Base: `AbstractPythonInterface`
(`src/pythoninterfaces/abstractpythoninterface.{h,cpp}`), com estado
`Unknown | NotInstalled | Installed | InProgress | MissingDependencies |
Broken` (`abstractpythoninterface.h:24`). Subclasses: fala
(`SpeechToText` → Whisper/Vosk, `src/pythoninterfaces/speechtotext*.cpp`)
e segmentação SAM2 (`SamInterface`, `saminterface.cpp`). A UI é
`PythonDependencyMessage` (botão Install/Abort) mais a página
Settings → Plugins (`src/dialogs/settings/pluginssettings.cpp`).

Fluxo:

1. **Descoberta do Python do sistema** — `systemPythonExec()`
   (`abstractpythoninterface.cpp:293`): no Windows procura `python` no
   `PATH`; fora dele, `python3`, honrando a primeira linha
   `#python3.9,…,python3.14` dos requirements (ex.:
   `data/scripts/whisper/requirements-whisper.txt:1`). No Windows essa
   checagem de versão compatível **não roda** (está fora do
   `#ifdef Q_OS_WIN`): qualquer `python` do PATH serve, mesmo incompatível
   com os wheels. Alternativa manual: "system python" por plugin
   (`speech_system_python(_path)`, `sam_system_python(_path)` em
   `src/kdenlivesettings.kcfg`; `speechtotext.cpp:59`,
   `saminterface.cpp:103`), que pula o venv.
2. **Criação do venv** — `setupVenv()` (`abstractpythoninterface.cpp:453`):
   `<python> -m venv <AppLocalDataLocation>/venv` (fala) ou `venv-sam`
   (SAM2, `saminterface.cpp:81`); binários em `Scripts/` no Windows,
   `bin/` nos demais (`getVenvBinPath()`, `:186`); executáveis `python`/
   `pip` no Windows, `python3`/`pip3` fora (`venvPythonExecs()`, `:243`).
   É **síncrono**: `waitForFinished(-1)` sem timeout, com um
   `qApp->processEvents()` antes para a mensagem aparecer. O comentário
   em `:472` registra que isso já falha em AppImage sem workaround.
   Se falhar, apaga o venv inteiro e mostra stdout+stderr crus.
   `venvPythonExecs()` também tenta "consertar" venv corrompido rodando
   `venv --upgrade` síncrono — e é chamado de caminhos de leitura,
   inclusive da detecção de backends do MCP (§1.5).
3. **Checagem** — `checkDependencies()` (`:546`) roda
   `data/scripts/checkpackages.py --check <pacotes>`; o script compara
   nomes normalizados com `importlib.metadata.distributions()` e imprime
   `Missing: <nome>`. Requirements `.txt` são expandidos em nomes por
   `parseDependencies()` (`:713`), que ignora linhas com `;`
   (environment markers) e corta em `>`/`<`/`=`.
4. **Instalação** — `installMissingDependencies()` (`:618`) pede
   confirmação (internet, vários minutos) e roda, concorrente via
   QtConcurrent, `checkpackages.py --install <requirements.txt>`. O
   script executa `python -m pip install -r <arquivo> --no-cache-dir`
   por item faltante, com `TMPDIR=~/.cache/pip-kdenlive-tmp-folder`.
   Variantes: `--force-install` (CUDA, via `installRequirements()`,
   `:786`), `--upgrade` (`updateDependencies()`, `:631`), `--details`
   (`pip freeze`, para versões).
5. **Feedback** — stdout do processo vira `installFeedback(QString)`
   linha a linha (`runScript()`, `:815`), exibido no log das
   configurações; não há percentual de pip nem etapa estruturada.
   Cancelamento é `abortScript` → `QProcess::kill`.

Problemas conhecidos desse desenho (são o motivo da fase):

- **Falha de pip é engolida.** Em `checkpackages.py` cada
  `subprocess.check_call` está num `except:` pelado que só imprime
  `failed installing <x>`; o script sai com código 0. `runScript()` vê
  sucesso e marca `Installed` (`abstractpythoninterface.cpp:880`).
  Resultado: "instalado" sem o pacote, erro só aparece depois, longe da
  causa. Idem `--upgrade`/`--force-install`.
- **`--upgrade` atualiza o que não foi pedido:** `upgradable =
  normalizedInstalled - required` — ou seja, tenta atualizar todos os
  pacotes instalados que *não* são dependência declarada.
- **Sem cache de wheels** (`--no-cache-dir`): cada retry/reinstalação
  baixa torch etc. de novo. E `TMPDIR` é variável POSIX; no Windows o
  pip usa `TEMP`/`TMP`, então o desvio de temporário não tem efeito lá —
  justamente a plataforma citada como bugada no PLAN.
- **GUI trava** na criação/reparo do venv (síncrono, sem timeout) e
  qualquer chamada a `venvPythonExecs()` pode disparar esse reparo.
- **Concorrência frágil:** `installInProgress` é um `static bool` global
  compartilhado entre fala e SAM2 (`abstractpythoninterface.cpp:21`);
  um plugin instalando bloqueia o outro com apenas um `qDebug`.
- **Erro cru:** mensagens são stdout/stderr do pip/venv sem tradução
  para "o que fazer" (sem Python, Python errado, sem rede, sem disco,
  antivírus/proxy, wheel inexistente para a versão).

Dependências declaradas hoje:

| Feature | Requirements | Conteúdo |
|---|---|---|
| Whisper | `data/scripts/whisper/requirements-whisper.txt` | `openai-whisper>=20240930,<=20250625`, `srt`, pin de `triton` no Linux |
| SeamlessM4T (opcional, `enableSeamless`) | `data/scripts/whisper/requirements-seamless.txt` | `sentencepiece`, `protobuf`, `transformers` |
| SAM2 | `data/scripts/automask/requirements-sam.txt` | zip do GitHub `facebookresearch/sam2@2b90b9f…`, `opencv-python` |
| CUDA (Whisper e SAM2) | `requirements-cuda{118,124,126,128,130,132,134}.txt` | `--index-url https://download.pytorch.org/whl/cuXXX` + `torch` |
| Vosk | (nomes soltos, `speechtotextvosk.cpp:24`) | `vosk`, `srt` |

A escolha do arquivo CUDA vem da detecção via `nvidia-smi`/`checkgpu.py`
em `pluginssettings.cpp:986`. Note que instalar CUDA é
`--force-install` de um requirements que só tem `torch`: troca a build
do torch no mesmo venv.

### 1.2 Whisper: catálogo dinâmico via script Python

- Lista: o diálogo `WhisperDownload`
  (`src/pythoninterfaces/dialogs/whisperdownload.cpp:72`) roda
  `data/scripts/whisper/whisperquery.py task=list`, que imprime
  `nome : url` de `whisper.available_models()` / `whisper._MODELS`
  (API privada do openai-whisper) mais `root_folder : …`. O C++ grava
  `whisperAvailableModels` (`nome=arquivo.pt`) e
  `whisperAvailableModelsHash` (`arquivo=hash`, extraído do penúltimo
  segmento da URL) nas configurações (`whisperdownload.cpp:213`), e
  esconde `large-v1/v2/v3` e `large-v3-turbo` da lista (duplicados de
  `large`/`turbo`).
- Pasta: `SpeechToTextWhisper::modelFolder()`
  (`speechtotextwhisper.cpp:189`) — `whisperModelFolder` das
  configurações, senão `$XDG_CACHE_HOME/whisper`, senão
  `~/.cache/whisper` **em todas as plataformas** (inclusive Windows e
  macOS, onde `~/.cache` não é o lugar idiomático). A lista `task=list`
  sobrescreve `whisperModelFolder` com o `root_folder` calculado pelo
  script, que usa a mesma regra.
- Download: `whisperquery.py task=download model=… download_root=…
  url=…` chama `whisper._download(url, path, False)` (privado). Sem
  retomada própria: abortar no diálogo mata o processo e **apaga** o
  arquivo parcial (`whisperdownload.cpp:150`, `:383`). Progresso é
  parseado de qualquer `%` no stdout, monotônico, sem bytes/velocidade/
  ETA (`installFeedback()`, `:113`). Existe `task=size` no script e
  parse no diálogo (`:218`), mas nenhum chamador envia `task=size`:
  tamanho antes de baixar não é mostrado (só o rótulo fixo
  "Download (1.4Gb)" do turbo em `pluginssettings.cpp:69`).
- Integridade: SHA-256 conferido após o download e ao abrir o diálogo,
  em thread (`checkHashes()`/`processHashCheck()`, `:308`/`:336`),
  contra o hash embutido na URL. Divergiu → **apaga o modelo** sem
  explicar (`deleteModel()`), marcando como não instalado.
- "Instalado" = arquivo `.pt` na pasta cujo nome consta no mapa
  `whisperAvailableModels` (`getInstalledModels()`,
  `speechtotextwhisper.cpp:226`). Um `.pt` válido fora do mapa é
  invisível; sem nunca ter aberto o diálogo, vale o default do
  `kdenlivesettings.kcfg` (`tiny…turbo`).
- `installNewModel()` abre o diálogo modal (`d.exec()`,
  `speechtotextwhisper.cpp:181`): não é chamável de headless/MCP.

### 1.3 SeamlessM4T: Hugging Face via `from_pretrained`

`data/scripts/whisper/seamlessquery.py task=download` chama
`AutoProcessor.from_pretrained("facebook/seamless-m4t-v2-large")` e
`SeamlessM4Tv2Model.from_pretrained(...)`; quem baixa/cacheia é a
biblioteca `transformers` (cache HF, ~10 GB segundo o texto de ajuda em
`pluginssettings.cpp:65`). A UI é `ModelDownloadWidget`
(`src/pythoninterfaces/dialogs/modeldownloadwidget.cpp`): barra
indeterminada até aparecer um `%` no stdout. Detecção de "instalado" é
a existência de `~/.cache/huggingface/hub/models--facebook--seamless-m4t-v2-large`
(`speechtotextwhisper.cpp:212`) — caminho fixo, ignora `HF_HOME`/
`HUGGINGFACE_HUB_CACHE`. Sem lista, sem remoção, sem verificação pela
nossa parte. O download só começa depois que as deps Seamless terminam
de instalar (encadeado por `scriptFinished` em
`pluginssettings.cpp:165`).

### 1.4 SAM2 e Vosk: KIO direto, sem integridade

- **SAM2:** catálogo estático em `data/scripts/automask/sammodelsinfo.rc`
  (4 modelos `sam2.1_hiera_{t,s,b+,l}`, URLs
  `dl.fbaipublicfiles.com`). Download é `KIO::file_copy` com
  `KIO::Overwrite` para `<AppData>/sam2models/`
  (`pluginssettings.cpp:562`); se nenhum modelo existe, baixa o tiny
  automaticamente (`installSamModelIfEmpty()`, `:635`). Sem hash, sem
  tamanho, sem progresso na UI (só desabilita o botão), sem retomada;
  arquivo parcial/corrompido conta como instalado
  (`SamInterface::getInstalledModels()`, `saminterface.cpp:45`, lista
  qualquer `*.pt`). `SamInterface::installNewModel()` retorna `false`
  sempre (`saminterface.cpp:61`).
- **Vosk:** sem catálogo. O usuário cola uma URL ou solta um arquivo;
  `getDictionary()` (`pluginssettings.cpp:780`) baixa via KIO para a
  pasta temporária e `processArchive()` (`:841`) extrai zip/tar para
  `<AppData>/speechmodels/` (ou pasta customizada
  `vosk_folder_path`). Instalado = subpasta com `mfcc.conf` ou
  `conf/mfcc.conf` (`speechtotextvosk.cpp:45`).
  `SpeechToTextVosk::installNewModel()` retorna `true` sem fazer nada
  (`speechtotextvosk.cpp:64`). Extração não valida caminhos do arquivo
  (zip-slip) nem integridade; falha de extração só vai para `qDebug`.

### 1.5 MCP hoje: só leitura de estado, via `transcribe backends`

Não existe ferramenta MCP de modelos. O que existe é a ação `backends`
de `transcribe` (`src/mcp/tools/transcribe_tools.cpp:180`): detecta
`kdenlive-whisper`, `kdenlive-vosk`, `whisper-cpp` e `openai-whisper`,
listando modelos **instalados** (`getInstalledModels()`) e, quando falta
algo, um `detail` textual apontando para Settings → Plugins
(`transcribe_tools.cpp:209`). O erro sem backend
(`noBackendMessage()`, `:277`) manda o usuário instalar manualmente.
Ou seja: um agente MCP consegue *diagnosticar* a ausência, mas não
*resolver* — nem baixar modelo, nem instalar deps, nem ver progresso.
Jobs assíncronos já existem para isso reusar: `JobRegistry`
(`src/mcp/jobs.h`, estados `queued|running|done|failed|cancelled`,
progresso 0..1, cancel callback) exposto pela ferramenta `jobs`
(`src/mcp/tools/jobs_tools.cpp`) e por Tasks no protocolo moderno
(ver `dev-docs/mcp/render.md`).

## 2. Desenho alvo

Princípio: **um catálogo, um motor de download, um estado** — GUI,
headless e MCP são três vistas do mesmo serviço. Nada de diálogo modal
como única via; nada de sucesso silencioso.

### 2.1 Catálogo de modelos (fonte única)

Um registro declarativo versionado no repo (não derivado de API privada
em tempo de execução), um item por modelo instalável:

```json
{
  "id": "whisper:turbo",
  "feature": "speech-whisper",
  "display_name": "Whisper turbo (large-v3-turbo)",
  "file_name": "large-v3-turbo.pt",
  "url": "https://…/large-v3-turbo.pt",
  "sha256": "…",
  "size_bytes": 1610612736,
  "license": "MIT",
  "requires": ["python-deps:whisper"],
  "min_ram_gb": 6
}
```

- IDs estáveis com prefixo de feature: `whisper:<nome>`,
  `seamless:seamless-m4t-v2-large`, `sam2:<tiny|small|base-plus|large>`,
  `vosk:<nome>` (catálogo Vosk curado; URL manual continua possível,
  §2.5). Dependências Python entram como itens instaláveis
  `python-deps:<whisper|seamless|sam2|vosk|cudaXXX>` apontando para os
  requirements existentes em `data/scripts/`.
- `sha256` e `size_bytes` obrigatórios para download automático
  (Whisper já tem hash na URL; SAM2 ganha hash no catálogo; Seamless
  fixa revisão do repo HF e confere pelo cache da biblioteca).
  Item sem hash só instala com confirmação explícita e marca
  `integrity: "unverified"` no estado.
- Atualizar o catálogo é commit revisado (como `sammodelsinfo.rc`
  hoje), não fetch remoto silencioso. Se um dia houver fetch, é opt-in
  e assinado — fora do escopo da Fase 14.
- Licença, tamanho e hardware mínimo no catálogo preparam o aceite da
  Fase 15 (catálogo documentado) sem duplicar fonte.

### 2.2 Motor de download

Um serviço C++ (sem GUI) usado por diálogo, settings e MCP:

- **Transferência retomável:** baixa para `<destino>.part`, com
  `Range` quando o servidor suporta; em falha de rede, mantém o
  `.part` e o próximo start retoma do offset (validando
  `ETag`/`Content-Length`; se mudou, recomeça e diz por quê).
  Concluiu → confere SHA-256 → rename atômico para o nome final.
  Hash divergiu → move para `<nome>.bad-<timestamp>` (não apaga em
  silêncio), estado `corrupt`, erro ensina a rebaixar.
- **Progresso honesto:** bytes baixados/total, velocidade média, ETA,
  etapa (`resolving|downloading|verifying|installing-deps|done`).
  Sem total conhecido, progresso indeterminado **declarado** como tal
  (nunca percentual inventado parseado de stdout).
- **Nunca bloqueia a GUI:** tudo em worker/job; criação de venv e pip
  inclusive (§2.3). Cancelar para o processo/transferência e mantém o
  `.part` para retomada, salvo pedido explícito de descartar.
- **Um download por item, fila global limitada** (ex.: 2 simultâneos);
  pedido duplicado retorna o job existente em vez de baixar duas vezes.
- **Pré-checagens antes de baixar:** espaço em disco (tamanho + margem),
  pasta gravável, URL HTTPS de host do catálogo. Falhou → erro
  estruturado antes de gastar banda.
- **Pastas por plataforma via `QStandardPaths`**, não `~/.cache` fixo:
  modelos em `AppLocalDataLocation/models/<feature>/` (Windows:
  `%LOCALAPPDATA%`, macOS: `~/Library/Application Support`, Linux:
  `~/.local/share`), com migração/leitura do legado
  (`~/.cache/whisper`, `sam2models/`, `speechmodels/`, cache HF) para
  não rebaixar o que o usuário já tem. `whisperModelFolder`/
  `vosk_folder_path` customizados continuam respeitados.

### 2.3 Dependências Python

- **Instalação como job** com etapas (`create-venv`, `pip-install`,
  `verify`), log capturado e anexado ao resultado do job (truncado,
  com caminho do log completo). Nada de `waitForFinished(-1)` em thread
  de GUI nem dentro de getter (`venvPythonExecs()` vira leitura pura;
  reparo é ação explícita/job).
- **Falha de pip falha o job:** `checkpackages.py` passa a sair ≠ 0
  listando o que falhou; estado só vira `Installed` após verificação
  pós-instalação (`--check` limpo + import smoke-test do módulo
  principal, ex.: `import whisper`). Corrigir também o `--upgrade`
  para atualizar só o declarado.
- **Python compatível no Windows:** aplicar a mesma regra
  `#python3.9…3.14` nas três plataformas; detectar e recusar com
  mensagem clara o stub da Microsoft Store (`WindowsApps\python.exe`
  sem instalação real) e Python sem `venv`/`ensurepip`. A mensagem diz
  onde baixar (python.org / gerenciador do SO) e que é preciso marcar
  "Add to PATH" no instalador do Windows — o passo que hoje vira
  "Cannot find python" sem saída.
- **Cache de wheels ligado** (remover `--no-cache-dir`), com cache em
  pasta do app (`CacheLocation/pip`) e `TMPDIR`/`TEMP`/`TMP` todos
  apontados para temporário do app — retry não rebaixa torch.
- **Retry com retomada de etapa:** pip falhou no meio → reexecutar
  continua do venv existente (pip pula o já instalado); venv quebrado
  → ação "rebuild" explícita que preserva modelos baixados.
- **Lock por feature, não global:** fala e SAM2 instalam em paralelo;
  dois pedidos para a mesma feature coalescem no mesmo job.
- Erros classificados com correção ensinada (§4): `no-python`,
  `python-version`, `no-network`, `proxy-or-tls`, `no-disk`,
  `wheel-unavailable`, `permission`, `antivirus-lock` (Windows:
  arquivo em uso ao substituir `.pyd`/`.exe`).

### 2.4 Estado unificado

Uma consulta de estado (GUI e MCP leem a mesma) por item do catálogo:

```
not_installed | downloading | verifying | installed | corrupt |
update_available | deps_missing | broken
```

com `installed_path`, `size_bytes`, `sha256_ok`, `job_id` quando em
andamento e `detail` legível. "Instalado" exige arquivo presente **e**
hash conferido (ou `unverified` declarado); `.pt` desconhecido na pasta
aparece como `unknown_file`, não some nem conta como modelo.

### 2.5 Fora do catálogo

URL manual de Vosk (e arquivo local) continua, mas pelo mesmo motor:
download retomável, extração com validação anti zip-slip (nenhum
caminho fora do destino), verificação de estrutura (`mfcc.conf`) antes
de marcar instalado, e estado visível. Via MCP, URL arbitrária é
operação destrutiva/rede: exige confirmação (§3.3) e nunca é o caminho
padrão.

## 3. MCP: ferramenta `models`

Nova ferramenta `models` em `src/mcp/tools/` (registro em
`toolregistry.cpp`, referência gerada em
`dev-docs/mcp/tools-reference.md`), reusando `JobRegistry`
(`src/mcp/jobs.h`) — download aparece em `jobs list` com
`kind: "model-download"` (deps: `kind: "python-deps"`) e em Tasks,
como render/transcribe.

### 3.1 Ações

| Ação | Entrada | Saída | Observações |
|---|---|---|---|
| `list` | `feature?` | itens do catálogo com estado (§2.4), tamanho, licença | somente leitura; funciona headless, sem rede |
| `status` | `model_id` ou `job_id` | estado + progresso (bytes, %, ETA, etapa) | somente leitura |
| `download` | `model_id`, `include_deps?` (default `true`) | `job_id` | instala deps faltantes antes, como etapas do mesmo job; idempotente: já instalado → retorna estado sem baixar; já baixando → mesmo `job_id` |
| `install_deps` | `feature` | `job_id` | só o venv/pip da feature (ex.: preparar sem baixar modelo) |
| `cancel` | `job_id` | estado | mantém `.part` para retomada |
| `remove` | `model_id` | removido + bytes liberados | destrutiva: confirmação (§3.3); nunca remove venv junto sem pedido separado |
| `verify` | `model_id` | `sha256_ok`, tamanho | re-hash sob demanda |

Exemplo de fluxo de um agente, do zero até transcrever:

```json
{"action": "list", "feature": "speech-whisper"}
{"action": "download", "model_id": "whisper:turbo"}
// → {"job_id": "job:…", "state": "running", "stage": "installing-deps"}
{"action": "status", "job_id": "job:…"}
// → {"state": "running", "stage": "downloading",
//    "bytes_done": 805306368, "bytes_total": 1610612736, "eta_s": 95}
{"action": "status", "job_id": "job:…"}
// → {"state": "done", "model_id": "whisper:turbo", "sha256_ok": true}
```

Depois disso, `transcribe backends` deve listar o modelo e
`transcribe start` funcionar sem o usuário abrir Settings. O erro
`noBackendMessage()` passa a citar `models download` como caminho
programático, não só o manual.

### 3.2 Anotações e permissões

- `list`/`status`/`verify`: `readOnlyHint=true`, permitidas em modo
  ReadOnly.
- `download`/`install_deps`: escrevem fora do projeto (pastas do app) e
  acessam rede — **não** são read-only; exigem modo Edit ou superior e
  `openWorldHint=true`. O destino é sempre a pasta de modelos do app
  (ou a customizada nas configurações), nunca caminho arbitrário do
  cliente: `model_id` é chave de catálogo, não URL nem path.
- `remove`: destrutiva, fluxo de `confirm_token` existente
  (`src/mcp/permissions.h`).
- Tamanho total (modelo + deps estimadas) vai no resultado/resumo de
  confirmação quando houver elicitação: baixar ~1,6 GB + torch não é
  surpresa aceitável. Sem elicitação, o `download` retorna o job e o
  cliente acompanha; cancelar é sempre possível.
- Headless (`--mcp`): `list`/`status`/`download` funcionam sem GUI —
  é o que destrava automação e o aceite em CI. Nada de `QDialog` no
  caminho.

### 3.3 Segurança

- Só HTTPS e hosts do catálogo para download automático; redirect para
  outro host é seguido só se continuar HTTPS, e o hash final é quem
  manda. URL manual (§2.5) exige confirmação e fica marcada
  `source: "manual-url"`, `integrity: "unverified"`.
- Hash conferido antes do rename; modelo corrompido nunca é entregue
  ao engine como se estivesse bom.
- Nome de arquivo vem do catálogo, sanitizado; extração de arquivo
  (Vosk) rejeita caminhos absolutos/`..`.
- Log do job não inclui variáveis de ambiente nem tokens; proxy do
  sistema é respeitado (pip e download), sem embutir credencial.

## 4. Troubleshooting (erro → causa → correção ensinada)

Cada erro do motor/deps tem código estável, mensagem para humano e
`hint` acionável — na GUI, no log e no resultado MCP (`error.code`,
`error.hint`). Mínimo:

| Código | Causa provável | Correção ensinada |
|---|---|---|
| `no-python` | Python ausente/fora do PATH; stub da Store no Windows | Instalar de python.org marcando "Add to PATH" (Windows) ou pelo gerenciador do SO; ou apontar "system python" em Settings → Plugins |
| `python-version` | Python fora de 3.9–3.14 (requirements) | Instalar versão suportada lado a lado; o app escolhe a compatível |
| `venv-create-failed` | sem `ensurepip`/`python3-venv` (Linux), AppImage, permissão | `sudo apt install python3-venv` (distros Debian/Ubuntu) ou equivalente; rodar fora do AppImage se for o caso |
| `no-network` / `proxy-or-tls` | offline, proxy corporativo, TLS interceptado | Conferir conexão/proxy do sistema; retry retoma do `.part`/cache |
| `no-disk` | espaço < tamanho + margem | Liberar X GB ou remover modelo (`models remove`); mostrar tamanhos |
| `wheel-unavailable` | sem wheel para Python/plataforma (ex.: ARM, Python novo demais) | Usar Python suportado; não compilar da fonte automaticamente |
| `hash-mismatch` | download corrompido ou arquivo trocado | Arquivo isolado como `.bad-*`; rebaixar com um clique/`models download` |
| `file-locked` | Windows: antivírus/outro processo segurando `.pyd`/modelo | Fechar o outro processo, aguardar e repetir; não apagar venv na mão |
| `deps-broken` | venv existe mas import falha | Ação "rebuild" da feature (preserva modelos); log anexado |
| `model-corrupt` | `.pt` truncado conta como instalado hoje | `models verify` → rebaixar só o modelo, sem tocar nas deps |

Regra de redação: a mensagem diz **o que falhou, onde, e o próximo
passo** — nunca só o stderr do pip. O stderr completo fica no log do
job, referenciado pelo caminho.

**Estado (a12):** implementado na tool MCP `models`
(`models_tools.cpp`): toda falha de job carrega
`result.{code,hint,retryable}` (+ `stage`/`exit_code`/`log_tail` ou
`http_status` quando aplicável); estágio de subprocesso é classificado
pela assinatura no log (`classifyStageFailure`), download HTTP pelo
`QNetworkReply::NetworkError`/status (`classifyNetworkError`), e
`depsStages` distingue `no-python` / `incomplete-install` /
`invalid_argument` já na resposta síncrona. `retryable=true` só quando
repetir a mesma chamada pode funcionar sem o usuário mudar nada
(rede, proxy/TLS, HTTP 5xx/429, arquivo travado, hash, pip genérico).
Códigos síncronos de argumento seguem o snake_case das outras tools
(`invalid_argument`, `stale_id`, `unsupported`, `busy`,
`not_installed`, `path_not_allowed`, `remove_failed`,
`not_cancellable`, `no_model_folder`, `deps_missing`); códigos de job
são os kebab-case da tabela acima (+ `http-error`, `pip-failed`,
`incomplete-install`). GUI (diálogos) ainda mostra texto livre — reusar
a mesma taxonomia lá é integração pendente.

## 5. Aceite por plataforma

Cenário-base (o do PLAN), executado do zero — perfil limpo, sem venv,
sem modelos, sem gambiarra manual — nas três plataformas, pela GUI
**e** via MCP headless:

1. `models list` mostra catálogo com tamanhos/licenças, tudo
   `not_installed`, sem rede.
2. `models download whisper:turbo` (ou clique equivalente) instala
   deps Python + modelo como um job, com progresso em bytes/ETA, GUI
   responsiva o tempo todo (editar timeline durante o download).
3. Ao fim: `sha256_ok=true`, `transcribe backends` lista `turbo`,
   transcrição de um clipe curto funciona offline.
4. **Falha simulada:** matar a rede no meio do download e do pip →
   job `failed` com código/hint corretos; religar e repetir →
   retoma do `.part`/cache (bytes já baixados não rebaixam; provar
   pelo contador), conclui e verifica.
5. Corromper 1 byte do modelo → `verify` acusa, estado `corrupt`,
   re-download conserta sem reinstalar deps.
6. Cancelar no meio → estado volta a `not_installed` com `.part`
   preservado; retomar conclui.

Específicos:

- **Windows** (plataforma do bug original): Python do python.org com
  PATH; também testar stub da Store (erro `no-python` ensinando, sem
  travar), caminho com espaços/acentos no perfil do usuário, antivírus
  ativo durante pip, e `TEMP`/`TMP` do app respeitados. Nada em
  `~/.cache` novo; legado detectado se existir.
- **Linux:** distro com `python3-venv` ausente (erro ensinando o
  pacote), AppImage (venv funciona ou erro claro com saída — fechar o
  TODO de `abstractpythoninterface.cpp:472`), `XDG_CACHE_HOME`/
  `XDG_DATA_HOME` customizados respeitados, legado `~/.cache/whisper`
  reaproveitado sem rebaixar.
- **macOS:** Python do sistema vs. python.org/Homebrew (escolha da
  versão compatível), Gatekeeper/quarentena em binários do venv,
  pastas em `~/Library/Application Support`, legado detectado.
- **SAM2/Seamless/Vosk:** mesmo cenário-base para `sam2:tiny`
  (hash conferido, sem download silencioso ao abrir settings —
  ou, se mantido o automático, como job visível/cancelável),
  Seamless com `HF_HOME` customizado respeitado, e Vosk por catálogo
  + URL manual com extração validada.
- **Regressão:** golden MCP novo cobrindo `models list/status` e o
  formato de erro; teste unitário do motor com servidor local
  (retomada, hash, redirect, `Range` ignorado pelo servidor);
  `checkpackages.py` saindo ≠ 0 em falha de pip tem teste próprio.

## 6. Migração e compatibilidade

- Configurações existentes (`whisperModelFolder`, `vosk_folder_path`,
  `speech/sam_system_python(_path)`, `enableSeamless`, modelo
  selecionado) continuam válidas; `whisperAvailableModels(Hash)` vira
  cache legado, não fonte de verdade.
- Modelos já baixados são adotados após verificação de hash (uma vez,
  em background, sem bloquear abertura de Settings).
- `transcribe` e os diálogos de fala/máscara não mudam de contrato;
  só passam a ler estado do serviço novo. `installNewModel()` modal
  pode continuar como atalho de GUI, implementado sobre o job.
- Fora de escopo da Fase 14: novos modelos/engines (Fase 15),
  marketplace, download de mídia/stock (Fase 17), scripts Python do
  usuário (Fase 18). O catálogo aqui é só o que já existe, arrumado.
