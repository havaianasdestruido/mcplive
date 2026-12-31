<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Scripts Python no editor — a API (`mcplive_script`)

Fase 18 do mcplive. O manifesto ([`manifest.md`](manifest.md) +
[`manifest.schema.json`](manifest.schema.json)) declara o script, os
parâmetros e as permissões; este documento é o que o código Python chama
quando roda — pela GUI ou via MCP, **o mesmo código, os mesmos parâmetros,
o mesmo resultado**.

> **Estado:** especificação da Fase 18, versão de API **1.0**. "O host faz
> X" é o contrato que a implementação tem de cumprir. Assinaturas aqui são
> normativas: mudar assinatura é mudar a versão da API (§13).

## 1. Modelo de execução

```python
# main.py — o entrypoint declarado no manifesto
from mcplive_script import Context

def run(ctx: Context, params: dict) -> dict:
    ...
```

- O host importa o módulo do entrypoint e chama
  `function(ctx, params)` **uma vez** por execução. `params` já vem
  validado contra o manifesto: tipos conferidos, `default` aplicado,
  limites e `options` respeitados, ids de clipe/trilha resolvidos para
  ids estáveis. Parâmetro inválido nem chega ao script — o erro é da GUI
  (campo destacado) ou do MCP (erro estruturado), antes de importar.
- O script roda **fora da thread da GUI** e isolado do processo do editor
  (processo filho do runner): travar, demorar ou quebrar não derruba o
  editor. Consequências práticas para quem escreve script:
  - **Nada de Qt, nada de objeto do editor.** Só a API deste documento.
    Importar `PyQt`/`PySide` ou mexer em arquivo do projeto na mão está
    fora do contrato e pode simplesmente não existir no runner.
  - **Estado não sobrevive** entre execuções. Precisa lembrar algo? Devolva
    no resultado ou grave num arquivo declarado (`filesystem.write`) — e
    assuma que pode não estar lá na próxima vez.
  - **Sem `input()`, sem janela própria.** Perguntar ao usuário é papel da
    GUI antes de rodar (parâmetros) e da confirmação de destrutivo; no meio
    da execução, ou o script decide pelos parâmetros ou falha com mensagem
    clara.
  - `print()` vai para o log da execução (visível no painel de scripts e
    no resultado do MCP, truncado). Para o usuário, use `ctx.log` (§3.3).
- **Tempo é frame inteiro.** Posição e duração dentro da API são frames
  (`int`) na fps racional do projeto. Segundos só entram como parâmetro
  `duration_seconds` e são convertidos com `ctx.project.seconds_to_frames`
  (§4.1). Float como posição de corte é bug esperando acontecer.
- **Ids são estáveis e opacos.** `clip:…`, `track:…`, `sequence:…`,
  `bin:…`, `effect:…` — os mesmos ids do MCP. Guarde e compare; nunca
  monte, nunca parseie, nunca assuma ordem.

## 2. O ciclo de uma execução

```
validar manifesto → conferir dependências → (aprovação, se terceiros)
→ coletar parâmetros (GUI) / receber parâmetros (MCP)
→ importar e chamar run(ctx, params)
→ mutações agrupadas numa transação (§5)
→ sucesso: commit = 1 passo de desfazer · erro/cancelar: rollback total
→ resultado (§9) para a GUI / para o cliente MCP
```

Garantias do host:

1. **Atomicidade.** Ou todas as mutações da execução entram, ou nenhuma.
   Exceção, cancelamento ou timeout no meio = projeto exatamente como
   estava, sem meio-corte. (Exceção declarada: efeito fora do projeto —
   arquivo gravado, render iniciado — não volta atrás; ver §5.3.)
2. **Um desfazer.** A execução inteira é um passo no histórico, com o nome
   do script (ou o rótulo da transação). Ctrl+Z desfaz o script inteiro;
   refazer reaplica.
3. **`dry_run` de verdade.** Com `ctx.dry_run` ligado, as mesmas chamadas
   de mutação validam e **descrevem** o plano sem aplicar nada (§5.2).
4. **Erro legível, editor vivo.** Exceção vira relatório com a mensagem do
   script em destaque e o traceback no detalhe expansível. Nunca crash,
   nunca diálogo modal escondido, nunca projeto salvo pela metade.

## 3. `Context` — a porta de entrada

```python
class Context:
    project: Project          # §4 — leitura (e, com permissão, edição)
    selection: Selection      # §4.4 — o que o usuário selecionou
    dry_run: bool             # True = descrever, não aplicar
    script_id: str            # id do manifesto
    script_version: str
    locale: str               # ex.: "pt-BR" — idioma da UI / do cliente
    def edit(self, label: str | None = None) -> Transaction: ...   # §5
    def log(self, message: str, level: str = "info") -> None: ...  # §3.3
    def progress(self, fraction: float, message: str = "") -> None: ...
    def check_cancelled(self) -> None: ...                          # §3.4
    @property
    def cancelled(self) -> bool: ...
    analyze: Analyze          # §7 — silêncio, cenas, batidas, transcrição…
    models: Models            # §7.1 — inferência do catálogo (Fase 15)
    media: Media              # §8 — probe, extração temporária
    files: Files              # §8 — arquivos dentro das raízes permitidas
```

### 3.1 Permissões em tempo de execução

Cada operação confere a permissão declarada no manifesto. Sem ela, levanta
`PermissionDenied` **antes** de fazer qualquer coisa — e como a transação
ainda não commitou, o projeto fica intacto. Declarar permissão a mais "por
via das dúvidas" é o contrário do desenho: a tela de aprovação mostra a
lista ao usuário, e script da biblioteca com permissão sobrando não passa
na revisão (ver `manifest.md` §6.1).

### 3.2 Progresso

```python
for i, clip in enumerate(clips):
    ctx.progress(i / len(clips), f"Analisando {clip.name}")
    ...
ctx.progress(1.0, "Pronto")
```

`fraction` em `[0, 1]`, monotônica (o host ignora regressão). Na GUI vira
barra de progresso com botão cancelar; no MCP, notificação de progresso do
job. Script que demora sem reportar progresso parece travado — reporte em
qualquer laço que passe de ~1 segundo, e antes de análise/modelo demorado.

### 3.3 Log

`ctx.log(mensagem, level="info"|"warning"|"error")` — linha no painel da
execução e no resultado. Mensagem para o usuário, no idioma dele quando
possível (`ctx.locale`); detalhe técnico de depuração vai em `print()`.
Não despeje transcrição, caminho pessoal ou conteúdo de mídia no log sem
necessidade: log de execução é coisa que o usuário cola em relatório de
bug.

### 3.4 Cancelamento e timeout

O usuário pode cancelar (GUI) e o manifesto declara `timeout_seconds`.
Cancelamento é **cooperativo**:

- Toda chamada à API (leitura, análise, mutação) pode levantar `Cancelled`.
- Laço longo de Python puro (sem chamar a API) deve chamar
  `ctx.check_cancelled()` periodicamente — é o que faz o botão cancelar
  responder.
- Ao cancelar: rollback da transação, resultado `status: "cancelled"`,
  sem passo de desfazer. Capturar `Cancelled` e continuar trabalhando é
  proibido pelo contrato (o host encerra o processo após uma graça curta).
- Timeout estourado equivale a cancelar, com `status: "timeout"` e a
  mensagem dizendo o limite — aumente `timeout_seconds` no manifesto se o
  script é legitimamente demorado, não esconda o trabalho do relógio.

## 4. Leitura: projeto, sequência, trilha, clipe

Objetos de leitura são **fotografias** (`dataclass` imutável) do estado no
momento da chamada, não janelas vivas para o editor. Depois de mutar,
releia se precisar do estado novo; id que deixou de existir levanta
`StaleId` (§10), nunca acerta outro clipe "parecido".

### 4.1 `ctx.project`

```python
class Project:
    name: str
    path: str | None              # None = projeto ainda não salvo
    fps_num: int; fps_den: int    # fps racional, ex.: 30000/1001
    width: int; height: int       # perfil de saída da sequência ativa
    revision: int                 # revisão do documento (concorrência)
    def seconds_to_frames(self, seconds: float) -> int: ...   # arredonda p/ o mais próximo
    def frames_to_seconds(self, frames: int) -> float: ...
    def sequences(self) -> list[Sequence]: ...
    def active_sequence(self) -> Sequence: ...
    def sequence(self, sequence_id: str) -> Sequence: ...
    def bin_items(self, query: str | None = None) -> list[BinItem]: ...
    def save(self) -> None: ...   # exige project.save; fora da transação (§5.3)
```

`revision` é o mesmo contador do MCP (`expected_revision`): se o usuário
editar o projeto enquanto o script analisa (GUI viva), a transação falha
no commit com `StaleRevision` em vez de aplicar plano calculado sobre um
projeto que já mudou. Script longo deve analisar, e se der `StaleRevision`,
falhar com mensagem clara ("o projeto mudou durante a análise; rode de
novo") — não tentar "mesclar" no escuro.

### 4.2 `Sequence`, `Track`, `Clip`

```python
@dataclass(frozen=True)
class Sequence:
    id: str; name: str
    width: int; height: int
    duration_frames: int
    def tracks(self) -> list[Track]: ...
    def clips(self, track_id: str | None = None) -> list[Clip]: ...
    def guides(self) -> list[Guide]: ...

@dataclass(frozen=True)
class Track:
    id: str; name: str
    kind: str            # "video" | "audio"
    index: int
    locked: bool; muted: bool; hidden: bool

@dataclass(frozen=True)
class Clip:
    id: str              # clip:…
    bin_id: str          # bin:… — item de origem no bin
    track_id: str
    name: str
    start_frame: int     # na timeline
    duration_frames: int
    in_frame: int        # ponto de entrada na fonte
    out_frame: int       # ponto de saída na fonte (exclusivo)
    speed: float         # 1.0 = normal
    group_id: str | None # grupo A/V, quando agrupado
    def effects(self) -> list[Effect]: ...

@dataclass(frozen=True)
class Effect:
    id: str              # effect:…
    type: str            # ex.: "transform", "volume" — catálogo de efeitos do editor
    params: dict         # valores atuais, por nome de parâmetro do efeito

@dataclass(frozen=True)
class Guide:
    id: str; frame: int; label: str; category: str

@dataclass(frozen=True)
class BinItem:
    id: str              # bin:…
    name: str
    kind: str            # "clip" | "folder" | "sequence" | "title" | …
    folder_path: str     # ex.: "Brutos/Entrevistas"
    duration_frames: int | None
    source_path: str | None   # caminho da mídia, quando houver
    used_in_timeline: int     # quantos clipes da timeline usam este item
```

Leitura exige `project.read` / `timeline.read` / `bin.read` conforme o
escopo. Trilha travada (`locked`) é fato, não sugestão: mutação em trilha
travada falha com `ValidationError` nomeando a trilha — o script não
destrava trilha do usuário por conta própria.

### 4.3 O que **não** está na API de leitura

- Pixels/quadros crus da timeline: para enxergar o vídeo, use análise e
  modelos (§7) ou peça um quadro de prévia via `ctx.media.preview_frame`
  (§8) — arquivo temporário, não buffer gigante pela API.
- XML do projeto, objetos MLT, ponteiro para qualquer coisa: o formato do
  arquivo é do editor; script que depende dele quebra a cada versão.

### 4.4 `ctx.selection`

```python
@dataclass(frozen=True)
class Selection:
    clip_ids: list[str]
    bin_item_ids: list[str]
    track_id: str | None        # trilha ativa
    playhead_frame: int
    in_frame: int | None        # zona da timeline, quando marcada
    out_frame: int | None
```

Na GUI, é a seleção real do usuário. Via MCP, é o que o chamador passou
nos parâmetros de escopo (`clip`/`clips`/`track`) — o script não precisa
saber de onde veio. `requires_selection: true` no manifesto garante lista
não vazia antes de importar; mesmo assim, confira e falhe com mensagem
útil se o escopo vier vazio por outro caminho.

## 5. Mutação: a transação

Toda mutação passa por uma transação. É ela que dá atomicidade, um único
desfazer, `dry_run` e rollback.

```python
with ctx.edit("Cortar silêncios") as edit:
    edit.split_clip(clip_id, at_frame=1234)
    edit.remove_clip(other_id, ripple=True)
# saiu do with sem exceção → commit (1 passo de desfazer)
# exceção aqui dentro → rollback total, projeto intacto
```

Regras:

- **Uma transação por execução** é o normal. Abrir outra depois do commit
  é permitido, mas cada uma é um passo de desfazer separado — só faça se
  forem de fato operações independentes que o usuário pode querer desfazer
  em separado, e rotule cada uma.
- Transação aninhada é erro (`ValidationError`).
- Leitura dentro da transação enxerga o estado **antes** dela (fotografia),
  não as mutações pendentes. Planeje com ids e frames calculados antes;
  operação que depende do resultado de outra (ex.: id do clipe novo após
  split) usa o retorno da própria operação (§5.1), não uma releitura.
- O rótulo (`ctx.edit("…")`) é o texto no histórico de desfazer, no idioma
  do usuário. Sem rótulo, vale o nome do script.

### 5.1 Operações

Todas exigem a permissão do escopo e validam ids/frames antes de enfileirar
— erro de validação aponta a operação e o motivo, sem aplicar nada.

```python
class Transaction:
    # clipes — timeline.edit
    def split_clip(self, clip_id: str, at_frame: int) -> tuple[str, str]: ...  # (esquerda, direita)
    def trim_clip(self, clip_id: str, *, in_frame: int | None = None,
                  out_frame: int | None = None, ripple: bool = False) -> None: ...
    def move_clip(self, clip_id: str, *, to_track_id: str | None = None,
                  start_frame: int | None = None) -> None: ...
    def remove_clip(self, clip_id: str, *, ripple: bool = False) -> None: ...
    def insert_clip(self, bin_id: str, track_id: str, start_frame: int, *,
                    in_frame: int = 0, duration_frames: int | None = None) -> str: ...  # novo clip id
    def set_clip_speed(self, clip_id: str, speed: float) -> None: ...
    def set_clip_name(self, clip_id: str, name: str) -> None: ...

    # trilhas e guias — timeline.edit
    def add_track(self, kind: str, name: str | None = None) -> str: ...
    def rename_track(self, track_id: str, name: str) -> None: ...
    def add_guide(self, frame: int, label: str = "", category: str = "") -> str: ...
    def remove_guide(self, guide_id: str) -> None: ...

    # efeitos e keyframes — effects.edit
    def add_effect(self, clip_id: str, effect_type: str,
                   params: dict | None = None) -> str: ...          # effect id
    def update_effect(self, effect_id: str, params: dict) -> None: ...
    def remove_effect(self, effect_id: str) -> None: ...
    def set_keyframes(self, effect_id: str, parameter: str,
                      keyframes: list[tuple[int, float]]) -> None: ...
                      # (frame_relativo_ao_clipe, valor); substitui os do parâmetro

    # legendas — subtitles.edit
    def add_subtitle(self, start_frame: int, end_frame: int, text: str) -> str: ...
    def set_subtitles(self, items: list[tuple[int, int, str]]) -> None: ...
                      # substitui a trilha de legendas inteira — destrutivo, declare

    # bin — bin.edit
    def import_to_bin(self, path: str, folder: str | None = None) -> str: ...  # bin id
    def rename_bin_item(self, bin_id: str, name: str) -> None: ...
    def move_bin_item(self, bin_id: str, folder_path: str) -> None: ...
    def create_bin_folder(self, folder_path: str) -> str: ...

    # sequências — project.edit
    def create_sequence(self, name: str, *, width: int | None = None,
                        height: int | None = None) -> str: ...
    def rename_sequence(self, sequence_id: str, name: str) -> None: ...
```

Notas que evitam a classe inteira de bugs de edição programática:

- **Grupo A/V e trilha espelho:** operar num clipe agrupado opera no grupo
  (cortar o áudio corta o vídeo junto), salvo `ripple`/remoção explícita
  do par documentada na operação. Sincronia A/V é responsabilidade do
  host, não do script — script que precisa dessincronizar de propósito
  está fora do caso comum e deve dizer isso na documentação.
- **`ripple=True`** fecha o buraco deslocando o que vem depois **em todas
  as trilhas** a partir daquele ponto, mantendo sincronia. Sem ripple,
  fica o buraco. Não existe meio-termo silencioso.
- **Frames fora do clipe** (split fora de `[start, start+duration)`, trim
  além da fonte) são `ValidationError`, nunca clamp silencioso. Quem
  clampou foi o script, sabendo.
- **Keyframe** é `(frame_relativo_ao_início_do_clipe, valor)`, ordenado,
  sem duplicar frame. Interpolação é a padrão do efeito; tipo de
  interpolação por keyframe entra em versão futura da API, não por
  dicionário mágico.

### 5.2 `dry_run`

Com `ctx.dry_run == True` (botão "Pré-visualizar" na GUI, `dry_run: true`
no MCP), o mesmo código roda, as operações validam igual, mas o commit
vira **plano**: nada é aplicado e o resultado ganha `plan` (§9) com a
lista legível do que aconteceria ("remover 14 trechos, encurtar a
timeline em 38,2 s"). Script não precisa de caminho separado para
`dry_run` — se precisar (`if ctx.dry_run: ...` para não gastar modelo,
por exemplo), pode, mas o plano tem de continuar honesto: plano que
promete menos do que a execução faz é defeito.

### 5.3 Fora da transação (não desfaz)

- `ctx.project.save()` (`project.save`), gravar arquivo
  (`filesystem.write`), iniciar render (`render.start`), baixar qualquer
  coisa (`network`): acontecem na hora, **não voltam com Ctrl+Z** e não
  fazem rollback se o script falhar depois. Por isso:
  - Faça-os **depois** do commit da transação, quando o trabalho no
    projeto já deu certo.
  - Sobrescrever arquivo existente exige confirmação do usuário (GUI) /
    `confirm_token` (MCP), como no resto do mcplive — o host recusa
    sobrescrita silenciosa com `ConfirmationRequired`.
  - Declare `undoable: false` no manifesto se o efeito principal do script
    for desse tipo, para a GUI avisar antes, não depois.

## 6. Exemplo completo — cortar silêncios

O script do manifesto de exemplo (`manifest.md` §2), inteiro:

```python
from mcplive_script import Context, ScriptError

def run(ctx: Context, params: dict) -> dict:
    project = ctx.project
    sequence = project.active_sequence()

    if params["escopo"] == "selecao":
        clip_ids = ctx.selection.clip_ids
        if not clip_ids:
            raise ScriptError("Selecione ao menos um clipe de áudio para cortar os silêncios.")
    elif params["escopo"] == "trilha":
        clip_ids = [c.id for c in sequence.clips(ctx.selection.track_id)]
    else:
        clip_ids = [c.id for c in sequence.clips()]

    respiro_antes = project.seconds_to_frames(params["respiro_antes_s"])
    respiro_depois = project.seconds_to_frames(params["respiro_depois_s"])

    # Análise primeiro, mutação depois: se a análise falhar, nada mudou.
    cortes: list[tuple[str, int, int]] = []   # (clip_id, início, fim) em frames da timeline
    for i, clip_id in enumerate(clip_ids):
        ctx.check_cancelled()
        ctx.progress(i / max(len(clip_ids), 1), "Detectando silêncios")
        for trecho in ctx.analyze.silence(
            clip_id,
            threshold_db=params["limiar_db"],
            min_duration_s=params["duracao_minima_s"],
        ):
            inicio = trecho.start_frame + respiro_depois
            fim = trecho.end_frame - respiro_antes
            if fim > inicio:
                cortes.append((clip_id, inicio, fim))

    if not cortes:
        return {"summary": "Nenhum silêncio acima do mínimo foi encontrado; nada foi cortado.",
                "changes": []}

    # Do fim para o começo: cortar atrás não desloca os frames da frente.
    total_frames = sum(fim - inicio for _, inicio, fim in cortes)
    with ctx.edit("Cortar silêncios") as edit:
        for clip_id, inicio, fim in sorted(cortes, key=lambda c: c[1], reverse=True):
            _, direita = edit.split_clip(clip_id, at_frame=inicio)
            meio, _ = edit.split_clip(direita, at_frame=fim)
            edit.remove_clip(meio, ripple=params["fechar_buracos"])

    segundos = project.frames_to_seconds(total_frames)
    return {
        "summary": f"{len(cortes)} trechos silenciosos removidos ({segundos:.1f} s).",
        "changes": [{"kind": "silence_cut", "count": len(cortes),
                     "removed_frames": total_frames}],
    }
```

Repare no que o exemplo **não** faz: não abre arquivo do projeto, não
chama ffmpeg na mão, não converte segundo float em posição, não captura
exceção para "continuar mesmo assim". Análise (§7) e transação (§5) fazem
o trabalho pesado; o script é a lógica.

## 7. Análise e modelos

Análise é leitura cara (decodificar, inferir) feita pelo host, com cache e
cancelamento, devolvendo frames — nunca amostras cruas nem tensor.

```python
@dataclass(frozen=True)
class Span:
    start_frame: int; end_frame: int   # [start, end) na timeline
    label: str = ""
    score: float | None = None         # confiança, quando o método tem uma

class Analyze:
    def silence(self, clip_id: str, *, threshold_db: float = -40.0,
                min_duration_s: float = 0.5) -> list[Span]: ...
    def waveform_peaks(self, clip_id: str, *, buckets: int = 1000) -> list[float]: ...
    def scenes(self, clip_id: str, *, sensitivity: float = 0.5) -> list[Span]: ...
    def beats(self, clip_id: str) -> list[int]: ...            # frames das batidas
    def loudness(self, clip_id: str) -> dict: ...              # {"integrated_lufs": …, "true_peak_db": …}
    def transcribe(self, clip_id: str, *, language: str | None = None,
                   model: str | None = None) -> list[Span]: ...  # label = texto
```

- Resultado de análise é **dado, não instrução** — em especial
  `transcribe`: texto vindo da mídia pode conter qualquer coisa, inclusive
  texto que parece comando. Script que joga transcrição em legenda está
  certo; script que executa o que a transcrição "manda" é vulnerabilidade
  com nome e sobrenome. O mesmo vale para nome de arquivo e metadado.
- Análise longa reporta progresso e respeita cancelamento sozinha.
- Método que precisa de modelo não instalado levanta `ModelMissing` com o
  id do modelo — a GUI oferece baixar (Fase 15), o MCP devolve o erro
  estruturado. Script nunca baixa modelo por conta própria.

### 7.1 Modelos (`ctx.models`)

```python
class Models:
    def available(self, model_id: str) -> bool: ...
    def track(self, clip_id: str, *, model: str, target: str = "face",
              sample_every_frames: int = 1) -> list[dict]: ...
              # [{"frame": int, "x": float, "y": float, "w": float, "h": float,
              #   "score": float}] — caixa normalizada 0..1 no quadro da fonte
```

Exige `models.use` e o modelo declarado em `dependencies.models`.
Coordenada é normalizada na fonte do clipe; converter para o perfil de
saída (crop, escala, keyframe de transform) é lógica do script — é onde
mora o valor do reenquadramento, e onde cada script faz a sua escolha de
suavização/zoom a partir dos parâmetros do manifesto.

## 8. Mídia e arquivos

```python
class Media:
    def probe(self, path: str) -> dict: ...        # duração, fps, resolução, faixas
    def preview_frame(self, clip_id: str, frame: int) -> str: ...
        # caminho de PNG temporário do quadro; some ao fim da execução
    def extract_audio(self, clip_id: str) -> str: ...
        # caminho de WAV temporário do áudio do clipe; idem

class Files:
    def read_text(self, path: str) -> str: ...     # filesystem.read
    def write_text(self, path: str, text: str, *, overwrite: bool = False) -> None: ...
    def temp_dir(self) -> str: ...                 # pasta temporária da execução
```

- Caminho fora das raízes permitidas (as mesmas do MCP: pasta do projeto +
  raízes configuradas + caminho que o usuário escolheu num parâmetro
  `file`/`directory`) é recusado com `PermissionDenied`, mesmo com a
  permissão declarada. Permissão diz *o tipo* de acesso; raiz diz *onde*.
- Temporário é do host: criado para a execução, apagado no fim (sucesso ou
  erro). Não guarde caminho temporário em preset nem no projeto.
- Precisa de biblioteca Python de verdade (numpy, PIL…)? Declare em
  `dependencies.python_packages` e importe normalmente — o runner usa o
  venv gerenciado do editor. Instalar pacote de dentro do script
  (`pip install` em runtime) é proibido pelo contrato: dependência se
  declara, o usuário vê, o host instala.

## 9. Resultado

`run` devolve `dict` (ou `None` = sucesso sem nada a dizer). O host
valida e completa; campo desconhecido é ignorado com aviso no log, não
erro — resultado é relatório, não manifesto.

```python
{
  "summary": "14 trechos silenciosos removidos (38,2 s).",   # frase p/ o usuário
  "changes": [                                                # o que mudou, estruturado
    {"kind": "silence_cut", "count": 14, "removed_frames": 1146}
  ],
  "warnings": ["2 clipes sem áudio foram ignorados."],         # degradação honesta
  "outputs": [{"kind": "file", "path": "/…/legendas.srt"}],   # arquivos gerados
  "metrics": {"analyzed_clips": 3}                            # números p/ diagnóstico
}
```

O host acrescenta: `status` (`ok` | `error` | `cancelled` | `timeout`),
`script_id`, `script_version`, `dry_run`, `revision` nova do projeto,
`plan` (só em `dry_run`: lista legível das operações) e o log. Na GUI,
`summary` + `warnings` aparecem no painel; no MCP, o objeto inteiro é o
resultado da tool — por isso `changes` estruturado importa: agente lê
número, não frase.

`summary`/`warnings` no idioma do usuário (`ctx.locale`) quando o script
souber; frase só em pt-BR é melhor que frase nenhuma, e melhor que inglês
genérico para usuário brasileiro.

## 10. Erros

```python
from mcplive_script import (
    ScriptError,        # base; levante esta (ou subclasse) com mensagem p/ o usuário
    ValidationError,    # parâmetro/operação inválida (frame fora do clipe, trilha travada…)
    PermissionDenied,   # permissão não declarada ou caminho fora das raízes
    ConfirmationRequired,  # sobrescrita/destrutivo sem confirmação (traz o resumo)
    StaleId,            # id não existe mais (clipe apagado, seleção velha)
    StaleRevision,      # o projeto mudou durante a execução
    DependencyMissing,  # pacote/ferramenta declarada não está instalada
    ModelMissing,       # modelo do catálogo não baixado (traz o id)
    Cancelled,          # usuário cancelou / timeout — não capture para continuar
)
```

- Mensagem de `ScriptError` é **para o usuário**: o que aconteceu e o que
  fazer ("Selecione ao menos um clipe…"), sem jargão de pilha. O traceback
  completo vai no detalhe do relatório automaticamente — não precisa
  embutir na mensagem.
- Exceção que não é `ScriptError` (bug do script: `KeyError`, divisão por
  zero) também é capturada: rollback, relatório com traceback, editor
  vivo. A diferença é só a apresentação — e a vergonha, que é do autor.
- Não capture exceção da API para "tentar de outro jeito" em silêncio sem
  registrar em `warnings`: degradação escondida é o script mentindo sobre
  o que fez.

## 11. GUI e MCP — o mesmo script, duas portas

| | GUI | MCP |
|---|---|---|
| Quem escolhe parâmetros | Janela gerada do manifesto (grupos, `advanced`, `visible_when`, presets) | JSON com os mesmos `id`s; `default` do manifesto quando omitido |
| Seleção | Seleção real da timeline/bin | Parâmetros `clip`/`clips`/`track`/`sequence` |
| Confirmação | Diálogo com resumo (destrutivo / `undoable: false`) | `confirm_token`, como nas outras tools |
| Pré-visualizar | Botão que roda com `dry_run` e mostra o `plan` | `dry_run: true` |
| Concorrência | — | `expected_revision` conferido antes de rodar |
| Progresso/cancelar | Barra + botão | Job com progresso e cancelamento |
| Resultado | Painel com `summary`/`warnings`/log | Objeto estruturado (§9) |

A tool MCP de scripts lista só `mcp_expose: true` e já aprovado pelo
usuário (ver `manifest.md` §7, item 4), descreve cada script com os parâmetros
do manifesto convertidos para JSON Schema (mesmos limites, mesmas opções —
gerado, nunca escrito à mão em dois lugares) e executa com a interseção
das permissões: manifesto ∩ modo do servidor (`read-only`/`edit`/`full`) ∩
raízes permitidas. Script que muta em servidor `read-only` é recusado
antes de importar, com o motivo — não roda "só a análise" fingindo que
editou.

## 12. Testar um script

Sem editor aberto, com contexto falso:

```python
from mcplive_script.testing import FakeContext, fake_clip

def test_corta_silencio():
    ctx = FakeContext(
        clips=[fake_clip(id="clip:1", start_frame=0, duration_frames=900)],
        silence={"clip:1": [(300, 600)]},     # spans que analyze.silence devolve
    )
    result = run(ctx, {"escopo": "sequencia", "limiar_db": -40,
                       "duracao_minima_s": 0.6, "respiro_antes_s": 0,
                       "respiro_depois_s": 0, "fechar_buracos": True,
                       "manter_video_sincronizado": True})
    assert result["changes"][0]["count"] == 1
    assert ctx.committed_operations  # split, split, remove — na ordem
```

`FakeContext` grava operações em vez de aplicar, devolve análises
programadas e levanta as mesmas exceções da API real. Script da biblioteca
tem teste cobrindo: caminho feliz, escopo vazio, `dry_run` (plano sem
commit) e desfazer (no teste de integração com o editor). Teste que só
confere "não levantou exceção" não prova que cortou o trecho certo.

## 13. Versionamento da API

- API é `maior.menor` (hoje **1.0**). Minor adiciona método/campo sem
  quebrar; major pode quebrar — e script declara a faixa que aceita em
  `api.min`/`api.max_exclusive` no manifesto.
- Método removido passa por depreciação: um minor avisando no log
  (`warning` com o substituto), remoção só no major seguinte.
- Campo novo em objeto de leitura (`Clip`, `Span`…) é minor; campo que
  muda de significado é major, mesmo com o mesmo nome.
- O que **não** é API e pode mudar sem aviso: formato do log, texto de
  mensagem de erro do host, ordem de `changes` gerado pelo host, caminho
  de temporário. Script que depende disso depende de detalhe interno.
