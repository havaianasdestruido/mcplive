<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Scripts Python no editor — o manifesto (`manifest.json`)

Fase 18 do mcplive: scripts em Python rodando **dentro do editor**, com
bastante parâmetro configurável e bastante documentação, chamáveis pelo
clique na GUI e — com os **mesmos parâmetros** — via MCP. Este documento é o
contrato do manifesto; o schema executável é
[`manifest.schema.json`](manifest.schema.json) (JSON Schema draft 2020-12,
`$id: urn:mcplive:script-manifest:1`) e a API que o script chama é
[`api.md`](api.md).

> **Estado:** especificação da Fase 18. Onde o texto diz "o host faz X", é o
> comportamento que a implementação (runner, GUI, tool MCP) tem de cumprir —
> não uma afirmação de que já cumpre. Divergência entre código e este
> contrato se resolve corrigindo um dos dois na mesma mudança, nunca
> deixando os dois contarem histórias diferentes.

## 1. Anatomia de um script

Um script é uma **pasta**, não um arquivo solto:

```
cortar-silencio/
├── manifest.json      # obrigatório — este contrato
├── main.py            # obrigatório — o entrypoint declarado no manifesto
├── README.md          # documentação longa (campo "documentation")
├── icon.svg           # opcional (campo "icon")
└── tests/             # opcional, ignorado pelo host
```

Regras da pasta:

- `manifest.json` fica na raiz da pasta do script. Sem manifesto, não é
  script: o host ignora a pasta (não tenta adivinhar nada do `.py`).
- Todo caminho no manifesto (`entrypoint.file`, `documentation`, `icon`) é
  **relativo à pasta do script**, sem `..` e sem caminho absoluto. O host
  resolve e confere que o resultado continua dentro da pasta antes de abrir.
- O nome da pasta não é identidade. A identidade é o `id` do manifesto;
  renomear/mover a pasta não muda presets nem histórico.

### Onde o host procura

| Origem | Local | Confiança |
|---|---|---|
| Biblioteca do mcplive | `data/scripts/editor/<pasta>/` no repositório, instalado junto do app | Revisada com o fork |
| Scripts do usuário | `<AppDataLocation>/scripts/editor/<pasta>/` (ex.: `~/.local/share/kdenlive/scripts/editor/` no Linux) | Código do próprio usuário |
| Scripts de terceiros instalados | mesma pasta do usuário, via instalador/catálogo futuro | **Não confiável até o usuário aprovar** (ver §7) |

Fora do escopo da v1, de propósito:

- **Script dentro do arquivo do projeto** (`.kdenlive`) ou ao lado dele
  executando ao abrir: projeto é dado, não código. Abrir o projeto de
  outra pessoa nunca pode rodar Python. Se um dia existir "script do
  projeto", ele entra como arquivo separado, com aprovação explícita por
  script e por versão — nunca automático.
- Manifesto em TOML/YAML/Python: um formato só, JSON, porque é o que a GUI,
  o MCP e o validador já falam. Comentário em manifesto não existe; texto
  explicativo vai em `description`/`documentation`.

### Colisão de `id`

Dois scripts com o mesmo `id`: o do usuário **sombreia** o da biblioteca
(é assim que o usuário corrige um script pronto sem recompilar), e a GUI
mostra a origem ("do usuário" × "biblioteca") para não ser silencioso.
Dois scripts do usuário com o mesmo `id`: o host lista os dois como erro
de instalação e não roda nenhum — escolher um no escuro seria pior.

## 2. Exemplo completo

Cortar silêncios — o exemplo de aceite da Fase 18 (limiar, respiro
antes/depois, duração mínima):

```json
{
  "$schema": "urn:mcplive:script-manifest:1",
  "schema_version": 1,
  "id": "org.mcplive.cortar-silencio",
  "version": "1.0.0",
  "api": { "min": "1.0", "max_exclusive": "2.0" },
  "name": { "pt-BR": "Cortar silêncios", "en": "Cut silences" },
  "description": {
    "pt-BR": "Detecta trechos silenciosos nos clipes selecionados e os remove da timeline, fechando os buracos. Tudo numa única etapa de desfazer.",
    "en": "Detects silent stretches in the selected clips and removes them from the timeline, closing the gaps. One single undo step."
  },
  "documentation": "README.md",
  "author": "mcplive contributors",
  "license": "GPL-3.0-only",
  "category": "audio",
  "tags": ["silencio", "corte", "voz"],
  "icon": "icon.svg",
  "entrypoint": { "file": "main.py", "function": "run" },
  "runtime": { "python_min": "3.11", "timeout_seconds": 1800, "cancellable": true },
  "parameter_groups": [
    { "id": "deteccao", "label": { "pt-BR": "Detecção", "en": "Detection" } },
    { "id": "corte", "label": { "pt-BR": "Corte", "en": "Cut" } }
  ],
  "parameters": [
    {
      "id": "escopo",
      "type": "enum",
      "label": { "pt-BR": "Aplicar em", "en": "Apply to" },
      "description": { "pt-BR": "Quais clipes entram na análise: só os selecionados, a trilha ativa inteira ou todas as trilhas de áudio da sequência.", "en": "Which clips are analyzed." },
      "options": [
        { "value": "selecao", "label": { "pt-BR": "Clipes selecionados", "en": "Selected clips" } },
        { "value": "trilha", "label": { "pt-BR": "Trilha ativa", "en": "Active track" } },
        { "value": "sequencia", "label": { "pt-BR": "Sequência inteira", "en": "Whole sequence" } }
      ],
      "default": "selecao",
      "group": "deteccao"
    },
    {
      "id": "limiar_db",
      "type": "number",
      "label": { "pt-BR": "Limiar de silêncio", "en": "Silence threshold" },
      "description": { "pt-BR": "Abaixo deste nível (dBFS) o trecho conta como silêncio. -40 dB serve para voz gravada em quarto; ambiente ruidoso pede -30 dB ou mais alto.", "en": "Below this level (dBFS) audio counts as silence." },
      "min": -80, "max": -5, "step": 1, "unit": "dB", "default": -40,
      "group": "deteccao"
    },
    {
      "id": "duracao_minima_s",
      "type": "duration_seconds",
      "label": { "pt-BR": "Silêncio mínimo para cortar", "en": "Minimum silence to cut" },
      "description": { "pt-BR": "Pausas mais curtas que isto ficam intactas — respiro natural de fala não é silêncio morto.", "en": "Pauses shorter than this are left alone." },
      "min": 0.05, "max": 30, "step": 0.05, "unit": "s", "default": 0.6,
      "group": "deteccao"
    },
    {
      "id": "respiro_antes_s",
      "type": "duration_seconds",
      "label": { "pt-BR": "Respiro antes da fala", "en": "Breathing room before speech" },
      "description": { "pt-BR": "Quanto silêncio deixar imediatamente antes de a fala recomeçar. 0 = corte seco.", "en": "Silence kept right before speech resumes. 0 = hard cut." },
      "min": 0, "max": 5, "step": 0.05, "unit": "s", "default": 0.15,
      "group": "corte"
    },
    {
      "id": "respiro_depois_s",
      "type": "duration_seconds",
      "label": { "pt-BR": "Respiro depois da fala", "en": "Breathing room after speech" },
      "description": { "pt-BR": "Quanto silêncio deixar logo depois que a fala termina, antes do corte. 0 = corte seco.", "en": "Silence kept right after speech ends. 0 = hard cut." },
      "min": 0, "max": 5, "step": 0.05, "unit": "s", "default": 0.2,
      "group": "corte"
    },
    {
      "id": "fechar_buracos",
      "type": "boolean",
      "label": { "pt-BR": "Fechar os buracos (ripple)", "en": "Close the gaps (ripple)" },
      "description": { "pt-BR": "Ligado: os clipes seguintes andam para trás e a timeline encolhe. Desligado: os trechos somem e ficam buracos no lugar.", "en": "On: later clips shift back. Off: gaps remain." },
      "default": true,
      "group": "corte"
    },
    {
      "id": "manter_video_sincronizado",
      "type": "boolean",
      "label": { "pt-BR": "Cortar o vídeo junto", "en": "Cut linked video too" },
      "description": { "pt-BR": "Corta os clipes de vídeo agrupados/espelhados junto com o áudio, mantendo a sincronia A/V.", "en": "Cut grouped/mirrored video clips together with the audio." },
      "default": true,
      "group": "corte", "advanced": true
    }
  ],
  "permissions": ["project.read", "timeline.read", "timeline.edit"],
  "dependencies": { "python_packages": [], "system_tools": [], "models": [] },
  "capabilities": {
    "requires_project": true,
    "requires_selection": false,
    "mutates_project": true,
    "undoable": true,
    "supports_dry_run": true,
    "mcp_expose": true,
    "destructive": true
  }
}
```

Reenquadrar seguindo o rosto (o outro exemplo de aceite) difere nos pontos
que importam: depende de modelo, mexe em efeito/keyframes, e o parâmetro
central é um `enum` de alvo:

```json
{
  "schema_version": 1,
  "id": "org.mcplive.reenquadrar-rosto",
  "version": "0.3.0",
  "api": { "min": "1.0", "max_exclusive": "2.0" },
  "name": { "pt-BR": "Reenquadrar seguindo o rosto", "en": "Reframe following the face" },
  "description": { "pt-BR": "Acompanha o rosto (ou a mão) no clipe selecionado e gera keyframes de posição/escala para manter o alvo no enquadramento de saída, ex.: vertical 9:16." },
  "documentation": "README.md",
  "license": "GPL-3.0-only",
  "category": "video",
  "tags": ["reframe", "vertical", "rosto", "ia"],
  "entrypoint": { "file": "main.py", "function": "run" },
  "parameters": [
    {
      "id": "alvo", "type": "enum",
      "label": { "pt-BR": "Seguir", "en": "Follow" },
      "description": { "pt-BR": "O que o modelo acompanha: o rosto maior, um rosto específico ou a mão.", "en": "What the model tracks." },
      "options": [
        { "value": "rosto", "label": { "pt-BR": "Rosto", "en": "Face" } },
        { "value": "mao", "label": { "pt-BR": "Mão", "en": "Hand" } }
      ],
      "default": "rosto"
    },
    {
      "id": "suavizacao", "type": "number",
      "label": { "pt-BR": "Suavização do movimento", "en": "Motion smoothing" },
      "description": { "pt-BR": "0 segue cada tremida da detecção; 1 é um movimento lento e cinematográfico que pode atrasar em viradas rápidas.", "en": "0 follows every jitter; 1 is slow and cinematic." },
      "min": 0, "max": 1, "step": 0.05, "default": 0.6
    },
    {
      "id": "zoom", "type": "number",
      "label": { "pt-BR": "Zoom", "en": "Zoom" },
      "description": { "pt-BR": "1.0 preenche o quadro de saída sem folga; valores maiores aproximam mais o alvo.", "en": "1.0 fills the output frame; higher zooms in." },
      "min": 1, "max": 4, "step": 0.05, "unit": "x", "default": 1.0
    }
  ],
  "permissions": ["project.read", "timeline.read", "timeline.edit", "effects.edit", "models.use"],
  "dependencies": {
    "models": [
      { "id": "face-detector", "reason": { "pt-BR": "Detecta e acompanha o rosto quadro a quadro.", "en": "Detects and tracks the face frame by frame." } }
    ]
  },
  "capabilities": {
    "requires_project": true, "requires_selection": true,
    "mutates_project": true, "undoable": true,
    "supports_dry_run": true, "mcp_expose": true, "destructive": false
  }
}
```

Os dois exemplos acima são validados contra o schema (ver §9); se um dia
não validarem, o defeito é do documento ou do schema — conserta-se na hora.

## 3. Campos de topo

| Campo | Obrigatório | Significado |
|---|---|---|
| `$schema` | não | Só para o editor de texto; o host ignora. |
| `schema_version` | **sim** | Inteiro, hoje `1`. Sobe só com mudança incompatível do formato. |
| `id` | **sim** | Identidade estável estilo reverse-DNS em minúsculas (`org.mcplive.cortar-silencio`). Presets, histórico, MCP e permissões aprovadas apontam para ele: **não reutilize nem renomeie**. |
| `version` | **sim** | SemVer do script. Mudança de comportamento que quebra preset = major. |
| `api` | **sim** | Faixa da API Python aceita: `{min, max_exclusive?}` em `maior.menor` (ver §8). |
| `name` | **sim** | Nome exibido (texto localizado, §4). |
| `description` | **sim** | 1–2 frases: o que faz e o que muda. É o texto da lista de scripts e o resumo da tool MCP. |
| `documentation` | recomendado | Markdown na pasta do script com a documentação longa: cada parâmetro explicado, exemplos, limitações, o que desfazer cobre. Script da biblioteca sem isto não entra. |
| `author`, `license`, `homepage` | recomendado | `license` é identificador SPDX; `homepage` só `https://`. Para script distribuído, os três são exigência de revisão, ainda que o schema não force (script pessoal não precisa). |
| `category` | não | Uma de: `edicao`, `audio`, `video`, `legendas`, `efeitos`, `organizacao`, `analise`, `exportacao`, `utilidades`. Lista fechada de propósito — categoria nova é mudança de schema. |
| `tags` | não | Busca na GUI; minúsculas com hífen, até 16. |
| `icon` | não | `.svg`/`.png` relativo à pasta. Sem ícone, usa o genérico. |
| `entrypoint` | **sim** | `{file, function}` — arquivo `.py` relativo e função de módulo chamada como `function(ctx, params)` (ver `api.md`). |
| `runtime` | não | `{python_min, timeout_seconds, cancellable}`. Padrões: sem mínimo declarado, 600 s, cancelável. |
| `parameters` | **sim** | Lista de parâmetros configuráveis (§5), na ordem da GUI. Pode ser vazia. |
| `parameter_groups` | não | Seções da janela de parâmetros; parâmetro aponta com `group`. |
| `permissions` | **sim** | Tudo que o script pode fazer (§6). Lista vazia só para script que não toca em nada (raro). |
| `dependencies` | não | Pacotes Python, ferramentas do sistema e modelos necessários (§6.3). |
| `capabilities` | **sim** | Comportamento prévio para GUI/MCP (§6.2). `mutates_project` é o único subcampo obrigatório. |

**Campo desconhecido é erro**, em qualquer nível (`additionalProperties:
false` em todo o schema). Typo em `permisions` tem de falhar na validação,
não virar script sem permissão declarada rodando em silêncio. O preço —
manifesto de versão futura não abre em host antigo — é o comportamento
certo: o host diz "script exige schema_version N, este mcplive entende até
M" em vez de interpretar metade.

## 4. Texto localizado

`name`, `description`, `label`, `reason` etc. aceitam:

- **string simples** — vale para todos os idiomas (script pessoal, sem
  cerimônia); ou
- **mapa idioma → texto** — chaves BCP 47 (`pt-BR`, `en`, `es`), com pelo
  menos `pt-BR` ou `en` presente (o schema exige).

O host escolhe: idioma da UI → `en` → `pt-BR` → qualquer um. Script da
biblioteca do mcplive entrega pelo menos `pt-BR` e `en` em `name`,
`description` e em **todo** `label`/`description` de parâmetro — parâmetro
sem documentação nos dois idiomas é o que a Fase 18 pediu para não existir
("bastante parâmetro configurável **e bastante documentação**").

## 5. Parâmetros

Cada parâmetro é um objeto com `id`, `type`, `label` e `description`
obrigatórios. O `id` é `snake_case` em minúsculas e é **API pública**:
é a chave em `params` (Python), no JSON do MCP e nos presets salvos.
Renomear `limiar_db` quebra preset de usuário — trate como renomear função
pública.

### 5.1 Tipos

| `type` | Valor em `params` | Controle na GUI | Observações |
|---|---|---|---|
| `boolean` | `bool` | caixa de seleção | |
| `integer` | `int` | spinbox inteiro / slider com `step` | `min`/`max` inclusivos |
| `number` | `float` | spinbox decimal / slider | `unit` é só exibição (`dB`, `%`, `px`) |
| `string` | `str` | campo de texto (`multiline` = área) | `max_length` opcional |
| `enum` | valor da opção | lista suspensa / botões | `options` obrigatório; `value` estável, `label` localizado |
| `color` | `str` `#RRGGBB` ou `#AARRGGBB` | seletor de cor | |
| `file` / `directory` | `str` (caminho) | seletor de arquivo/pasta | `file_filter` só p/ `file`, só apresentação |
| `clip` / `track` / `sequence` / `bin_item` | `str` (id estável) | seletor a partir da seleção/timeline | ids `clip:…`, `track:…`, `sequence:…`, `bin:…` — os mesmos do MCP |
| `clips` | `list[str]` | lista de clipes selecionados | |
| `duration_seconds` | `float` ≥ 0 | campo de duração | segundos; converter p/ frames é da API (`api.md`) |
| `time_frame` | `int` ≥ 0 | campo de timecode/frame | frame absoluto na sequência alvo |

Tempo é o ponto onde script de vídeo costuma errar, então a regra é dura:
**duração entra em segundos (`duration_seconds`), posição absoluta entra em
frames inteiros (`time_frame`), e dentro do script tudo vira frame inteiro**
na fps racional do projeto. Nada de "segundo float" circulando como posição
de corte — é assim que nasce corte um frame fora do lugar.

### 5.2 Campos do parâmetro

| Campo | Vale para | Significado |
|---|---|---|
| `default` | todos | Valor inicial na GUI e assumido no MCP quando omitido. Tem de ser do tipo e dentro de `min`/`max`/`options` (o host confere; JSON Schema não cruza campos). |
| `required` | todos | Sem valor e sem `default`, não roda. `required: true` **com** `default` é contradição e o host rejeita. |
| `min`, `max`, `step` | numéricos | Limites inclusivos; `step` é do controle da GUI, não arredonda valor vindo do MCP. Proibidos nos tipos não numéricos (schema). |
| `unit` | numéricos | Texto ao lado do campo. Só apresentação. |
| `options` | `enum` | `[{value, label, description?}]`. Obrigatório em `enum`, proibido fora (schema). |
| `file_filter` | `file` | Ex.: `*.srt *.vtt`. Apresentação; validar extensão de verdade é do script. |
| `multiline`, `max_length` | `string` | Área de texto; teto de caracteres. |
| `group` | todos | `id` de um `parameter_groups`. Sem grupo = seção principal. |
| `advanced` | todos | Recolhido em "Avançado" na GUI; continua visível e aceito no MCP. |
| `visible_when` | todos | `{parameter, equals}`: mostra só quando outro parâmetro tem aquele valor. **Só apresentação** — valor escondido continua em `params` e continua valendo. Script não pode depender de parâmetro escondido estar "desligado". |

### 5.3 Validação em duas camadas

1. **Schema** (`manifest.schema.json`): forma, tipos, padrões, campos
   proibidos por tipo, `enum` sem `options`, etc.
2. **Host** (o que schema não expressa): ids de parâmetro/grupo únicos;
   `group` e `visible_when.parameter` apontam para algo que existe;
   `min ≤ max`; `default` dentro do tipo/limites/opções; `required` sem
   `default`; `capabilities.mutates_project` coerente com as permissões
   `*.edit` (§6.2); caminhos relativos não escapam da pasta; `api` inclui
   a versão da API do host.

Manifesto inválido não some da lista: a GUI mostra o script esmaecido com
o erro de validação legível (campo + motivo), e o MCP o omite da lista de
executáveis mas o expõe no diagnóstico. Sumir em silêncio faz o usuário
achar que o script "não instalou".

### 5.4 Presets do usuário

Valores que o usuário salva ("meu corte de podcast") são **presets**, fora
do manifesto: o host guarda `{script_id, script_version, values}` na
configuração do usuário. Preset com parâmetro que não existe mais: o host
ignora a chave desconhecida e avisa; preset com valor fora dos limites
novos: clampa e avisa. Nunca recusa abrir a janela por causa de preset
velho.

## 6. Permissões, capacidades e dependências

### 6.1 Permissões

`permissions` declara, antes de rodar, tudo que o script pode fazer. A API
recusa operação sem a permissão correspondente (`PermissionDenied`, ver
`api.md`), mesmo que o script tente.

| Permissão | Cobre |
|---|---|
| `project.read` | Ler informações do projeto (perfil, fps, sequências) |
| `project.edit` | Mutar o projeto fora de timeline/bin (ex.: criar sequência) |
| `project.save` | Salvar o arquivo do projeto |
| `bin.read` / `bin.edit` | Ler / organizar o bin (renomear, mover, pastas, importar) |
| `timeline.read` / `timeline.edit` | Ler / mutar clipes, trilhas, guias da timeline |
| `effects.edit` | Adicionar/alterar/remover efeitos e keyframes |
| `subtitles.edit` | Criar/alterar legendas |
| `filesystem.read` / `filesystem.write` | Arquivos fora do projeto — sempre dentro das raízes permitidas e, na GUI, dos caminhos que o usuário escolheu nos parâmetros `file`/`directory` |
| `network` | Qualquer acesso de rede |
| `subprocess` | Rodar executável externo |
| `models.use` | Inferência com modelo do catálogo (Fase 15) |
| `render.start` | Disparar render/exportação |

Princípio do mínimo: declare só o que usa. A tela de aprovação (§7) mostra
a lista em linguagem humana; script que pede `network` + `filesystem.write`
para cortar silêncio tem de se explicar na documentação — e provavelmente
não passa na revisão da biblioteca.

### 6.2 Capacidades

| Campo | Padrão | Significado |
|---|---|---|
| `requires_project` | `true` | `false` só para utilidade sem projeto. |
| `requires_selection` | `false` | GUI desabilita sem seleção; MCP exige os ids no parâmetro de escopo. |
| `mutates_project` | — (obrigatório) | Pode alterar projeto/timeline/bin. Tem de bater com as permissões: muta ⇒ alguma `*.edit`/`project.save`; alguma `*.edit` ⇒ muta. Divergência é erro de validação. |
| `undoable` | `true` | Toda mutação numa única transação desfazível. `false` exige aviso na GUI e `confirm_token` no MCP — e justificativa na documentação. |
| `supports_dry_run` | `true` | Aceita `dry_run` e devolve o plano sem aplicar. Script que muta deve suportar. |
| `mcp_expose` | `false` | Aparece na tool MCP de scripts. Opt-in do autor; para script de terceiros, o usuário também pode desligar. |
| `destructive` | `false` | Remove/substitui conteúdo de forma relevante. MCP: `confirm_token`; GUI: confirmação com resumo do que some. |

### 6.3 Dependências

```json
{
  "python_packages": [
    { "name": "numpy", "version": ">=1.26,<3",
      "reason": { "pt-BR": "Análise de forma de onda.", "en": "Waveform analysis." } }
  ],
  "system_tools": [
    { "name": "ffmpeg", "optional": true,
      "reason": { "pt-BR": "Extração de áudio mais rápida.", "en": "Faster audio extraction." } }
  ],
  "models": [
    { "id": "whisper-large-v3",
      "reason": { "pt-BR": "Transcrição para gerar legendas.", "en": "Transcription for captions." } }
  ]
}
```

- `python_packages`: nome do PyPI + restrição PEP 440 opcional. **Sem URL,
  sem caminho local, sem `git+https`** — manifesto não é vetor de instalação
  arbitrária. Quem instala é o gerenciador de dependências do editor
  (venv próprio, como já fazem whisper/SAM), com o usuário vendo.
- `system_tools`: executável procurado no `PATH` pelo host. Sem caminho no
  manifesto; rodar de fato exige também a permissão `subprocess`.
- `models`: id no catálogo da Fase 15. Baixar modelo é decisão do usuário
  na UI de modelos; script não baixa modelo por conta própria (e sem
  permissão `network`, nem tenta).
- `optional: true` = o script degrada sem aquilo **e diz isso no
  resultado** (`warnings`), não finge que fez o trabalho completo.
- Faltando dependência obrigatória, o host **não importa o script**: mostra
  o que falta, o `reason` e o caminho para instalar. Erro de import no meio
  da execução é defeito do host, não do script.

## 7. Segurança — o que o manifesto é e o que não é

Honestidade primeiro: **Python é código com os poderes do usuário.**
Permissão declarada não é sandbox. O desenho da Fase 18 em camadas:

1. **A API é o caminho normal.** Mutação de projeto só pela API
   (`api.md`), que confere permissão, agrupa em transação desfazível e
   respeita `dry_run`. Script bem-comportado nunca precisa sair dela.
2. **Isolamento de processo.** O runner executa o script fora do processo
   do editor (ou, no mínimo, fora da thread da GUI, com cancelamento e
   traceback capturado): script que trava, estoura memória ou dá
   `segfault` via biblioteca nativa não derruba o editor nem perde o
   projeto. Erro vira relatório legível, não crash.
3. **Consentimento informado.** Script da biblioteca: confiança do fork.
   Script do usuário: é código dele. Script de **terceiros** (baixado,
   recebido, catálogo): primeira execução mostra nome, autor, permissões
   em linguagem humana e dependências, e só roda com aprovação; aprovação
   vale para aquele `id`+`version`+conjunto de permissões — mudou a versão
   ou pediu permissão nova, pergunta de novo.
4. **MCP é mais restrito que a GUI, nunca menos.** Só script com
   `mcp_expose: true`; os modos de permissão do servidor MCP
   (`read-only`/`edit`/`full`, raízes permitidas, `confirm_token` para
   destrutivo) valem por cima das permissões do manifesto — a interseção
   é o que vale. Agente não aprova script de terceiros no lugar do usuário:
   script não aprovado não aparece como executável no MCP.
5. **Rede e disco são opt-in declarados.** Sem `network`, o host bloqueia
   o que consegue bloquear no runner e a revisão da biblioteca reprova
   quem tenta. Sem `filesystem.*`, caminho fora do projeto e dos
   parâmetros escolhidos pelo usuário é recusado pela API.

O que isto **não** protege: script aprovado pelo usuário fazendo o que a
permissão dele permite, mas com intenção ruim; biblioteca nativa maliciosa
dentro de um pacote Python aprovado; usuário aprovando sem ler. É o mesmo
modelo de extensão de qualquer editor — a defesa é declaração clara,
revisão da biblioteca e aprovação por versão, não fingir um sandbox que
Python não tem.

## 8. Versionamento e compatibilidade

- **`schema_version`** (formato do manifesto): inteiro. Host que entende
  até `N` recusa manifesto `> N` com mensagem clara, sem tentar interpretar.
- **`api.min` / `api.max_exclusive`** (API Python): o host roda o script se
  `min ≤ api_do_host < max_exclusive`. API nova só adiciona (minor) ou
  quebra de propósito (major); script que declarou teto continua rodando
  nas versões que ele conhece.
- **`version`** (script): SemVer. Preset e aprovação de terceiros são por
  `id`; aprovação revalida quando `version` ou permissões mudam (§7, item 3).
- Parâmetro novo com `default`: compatível. Parâmetro removido/renomeado,
  `options[].value` renomeado, permissão nova: mudança maior do script.

## 9. Validar um manifesto

Com Python e `jsonschema` (o mesmo que a CI deve usar):

```python
import json, pathlib
import jsonschema

schema = json.loads(pathlib.Path("dev-docs/scripts/manifest.schema.json").read_text())
manifest = json.loads(pathlib.Path("cortar-silencio/manifest.json").read_text())
jsonschema.Draft202012Validator.check_schema(schema)   # o schema em si é válido
jsonschema.validate(manifest, schema)                  # levanta com campo + motivo
```

Isso cobre a camada 1 (§5.3). A camada 2 é do host; script da biblioteca
precisa passar nas duas, e o teste da biblioteca deve validar **todos** os
manifestos empacotados a cada mudança — manifesto quebrado na biblioteca é
bug de release, não do usuário.

## 10. Checklist para entrar na biblioteca

- [ ] `manifest.json` válido nas duas camadas; `id` no namespace do projeto
      (`org.mcplive.…`) e nunca reutilizado.
- [ ] `name`/`description` e todo `label`/`description` de parâmetro em
      pt-BR **e** en; `documentation` com cada parâmetro explicado,
      exemplos de uso e limitações conhecidas.
- [ ] Parâmetros com `default` sensato: rodar sem tocar em nada faz a coisa
      certa no caso comum.
- [ ] Permissões mínimas; sem `network`/`subprocess`/`filesystem.*` sem
      justificativa escrita na documentação.
- [ ] `mutates_project` ⇒ `undoable` e `supports_dry_run` verdadeiros, ou
      justificativa explícita; destrutivo marcado como `destructive`.
- [ ] Dependências declaradas com `reason`; nada de instalar pacote/modelo
      por conta própria.
- [ ] Erro legível: exceção com mensagem para o usuário, sem traceback cru
      como única explicação (o traceback vai no detalhe, ver `api.md`).
- [ ] Teste com projeto de exemplo cobrindo aplicar + desfazer + `dry_run`.
