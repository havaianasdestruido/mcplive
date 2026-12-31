<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Scripts Python no editor — exemplos completos (Fase 18)

Três exemplos completos, do parâmetro ao resultado, para quem vai
escrever ou usar scripts dentro do mcplive:

1. **[Cortar silêncios](#exemplo-1--cortar-silêncios)** — o script de
   biblioteca clássico: limiar de detecção, respiro antes/depois do
   corte, duração mínima, ripple/lift/só marcar.
2. **[Reenquadrar seguindo rosto ou mão](#exemplo-2--reenquadrar-seguindo-rosto-ou-mão)**
   — enquadramento vertical (9:16 etc.) seguindo a pessoa detectada por
   modelo de IA, com suavização e keyframes.
3. **[Script do usuário do zero](#exemplo-3--script-do-usuário-do-zero)**
   — um script pessoal pequeno (capítulos a partir dos clipes),
   instalado na pasta do usuário, sem recompilar nada.

O modelo comentado para começar um script novo fica em
[`data/scripts/_template/`](../../data/scripts/_template/README.md).
Este documento mostra o modelo preenchido de verdade.

> **Estado do contrato (leia antes de copiar):** a API
> `SCRIPT`/`PARAMS`/`run(ctx, params)` e os métodos de `ctx` usados
> abaixo são o **contrato proposto da Fase 18**, escrito junto com os
> demais agentes da fase (host de scripts, biblioteca, interface, MCP).
> Os exemplos foram feitos para serem a referência de uso desse
> contrato; se na integração algum nome mudar, exemplos e modelo mudam
> junto — não trate nome daqui como API publicada antes dessa
> conferência. O que **não** é negociável, venha o nome que vier:
> parâmetros documentados e iguais na interface e no MCP, plano antes
> de editar, `dry_run` sem mutação, uma transação = um passo de undo,
> tempos em frames inteiros.

## O contrato em uma página

Todo script é um módulo Python com três coisas:

```python
SCRIPT = {...}   # id, nome, descrição, categoria, versão, requires, destructive
PARAMS = [...]   # cada parâmetro: name, type, label, description, default, limites
def run(ctx, params): ...   # devolve dict JSON-serializável
```

`params` chega **já validado** contra `PARAMS` (tipo certo, dentro dos
limites, default aplicado). Os mesmos nomes de parâmetro aparecem na
tela do editor e na chamada MCP — humano e agente configuram a mesma
coisa, com a mesma documentação (`description` de cada parâmetro).

`ctx` é o acesso ao editor:

| Acesso | O que é |
|---|---|
| `ctx.sequence` | Sequência ativa: `fps`, `width`, `height`, `clips`. |
| `ctx.selection.clips` | Clipes selecionados na timeline. |
| `ctx.dry_run` | `True` = só planejar e devolver o plano, sem alterar nada. |
| `ctx.log(msg)` | Linha no painel de log do script. |
| `ctx.progress(frac)` | Progresso `0.0..1.0` para a barra da interface. |
| `ctx.cancelled()` | `True` se o usuário cancelou; confira em laços longos. |
| `ctx.transaction(nome)` | Context manager: tudo dentro vira **um** passo de undo; exceção ou cancelamento dentro = rollback completo. |
| `ctx.timeline.add_guide(frame, name)` | Cria guia/marcador num frame da timeline. |
| `ctx.timeline.lift_delete(start, end, track_id)` | Remove o trecho daquela track deixando o buraco (nada anda). |
| `ctx.timeline.ripple_delete(start, end)` | Remove o trecho e puxa **todas** as tracks para trás (mantém sincronia A/V). |
| `ctx.analysis.silences(clip, threshold_db, min_duration_frames)` | Intervalos de silêncio do clipe, em frames da timeline: lista de `(start, end)`. |
| `ctx.analysis.track_subject(clip, subject, model, sample_every_frames)` | Detecções do assunto no clipe: lista de `{"frame", "x", "y", "w", "h", "confidence"}`, frame relativo ao início do clipe, caixa normalizada `0..1`. |
| `clip.set_reframe_keyframes(aspect, keyframes)` | Aplica keyframes de reenquadramento: `{"frame", "x", "y", "scale"}`, frame relativo ao clipe, `x`/`y` = centro do recorte normalizado, `scale` = zoom do recorte. |

Cada clipe expõe `id`, `name`, `track_id`, `start_frame`, `end_frame`
(frames inteiros na timeline, intervalo `[start, end)`).

Regras que os três exemplos seguem — e que valem para qualquer script:

1. **Plano antes de edição.** Calcule tudo, depois aplique. Em
   `dry_run`, devolva o plano e pare.
2. **Toda edição dentro de `ctx.transaction(...)`.** Um Ctrl+Z desfaz
   a execução inteira; erro no meio não deixa o projeto pela metade.
3. **Frames inteiros na timeline.** Converta ms/s para frames uma vez,
   com `ctx.sequence.fps`.
4. **Erro esperado = mensagem clara em pt-BR** (`ValueError`/
   `RuntimeError`). O editor mostra mensagem + traceback num painel,
   sem cair.
5. **Retorno JSON-serializável** resumindo examinado/planejado/aplicado
   — é o que a interface resume e o que o MCP devolve ao agente.

Chamada MCP equivalente (nome da tool a confirmar na integração; os
parâmetros são os mesmos da tela):

```json
{
  "tool": "script_run",
  "arguments": {
    "script_id": "cut-silence",
    "dry_run": true,
    "params": { "threshold_db": -38.0, "min_silence_ms": 500 }
  }
}
```

---

## Exemplo 1 — Cortar silêncios

**O que faz:** encontra os silêncios nos clipes escolhidos e remove
cada um, deixando um respiro configurável antes/depois do corte para a
fala não ficar colada. É o script de biblioteca `cut-silence`.

**O que ele não faz:** não mexe no áudio dentro do trecho mantido, não
cria transição entre os cortes e não adivinha silêncio "de conteúdo"
(pausa dramática continua sendo silêncio para ele — ajuste a duração
mínima).

### Parâmetros

| Parâmetro | Tipo | Default | O que muda |
|---|---|---|---|
| `threshold_db` | float (dB) | `-40` | Abaixo deste volume é silêncio. Mais perto de 0 (ex.: `-25`) corta até respiração e ruído de fundo; muito baixo (ex.: `-55`) só corta silêncio quase absoluto. Grave um trecho, veja o medidor e ponha o limiar ~6 dB acima do ruído da sala. |
| `min_silence_ms` | int (ms) | `600` | Silêncio mais curto que isto é mantido (pausa natural entre frases). Aumente para um corte mais conservador; diminua para um ritmo mais frenético. |
| `padding_before_ms` | int (ms) | `120` | Respiro mantido **depois da fala anterior**, antes do corte. `0` = corte seco colado no fim da fala. |
| `padding_after_ms` | int (ms) | `180` | Respiro mantido **antes da próxima fala**. Costuma ser maior que o anterior: é o "ar" de entrada da frase. |
| `merge_gap_ms` | int (ms) | `250` | Dois silêncios separados por menos que isto viram um corte só (evita microtrecho de ruído entre eles). |
| `mode` | enum | `ripple` | `ripple`: remove e puxa tudo para trás (timeline encurta, sincronia mantida). `lift`: remove deixando buraco. `markers`: não remove nada, só marca guias onde cortaria — ótimo para conferir antes. |
| `only_selected` | bool | `true` | Só os clipes selecionados, ou todos os da sequência ativa. |

### Código completo

```python
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Cortar silêncios dos clipes selecionados (ou da sequência inteira)."""

SCRIPT = {
    "id": "cut-silence",
    "name": "Cortar silêncios",
    "description": (
        "Remove os trechos de silêncio dos clipes, deixando um respiro "
        "configurável antes e depois de cada corte. No modo 'só marcar' "
        "não remove nada: cria guias onde cortaria, para conferir antes."
    ),
    "category": "Áudio",
    "version": "1.0.0",
    "author": "mcplive contributors",
    "requires": [],
    "destructive": True,
}

PARAMS = [
    {
        "name": "threshold_db", "type": "float",
        "label": "Limiar de silêncio",
        "description": (
            "Abaixo deste volume (dB) o trecho conta como silêncio. "
            "Mais perto de 0 corta até respiração; muito baixo só "
            "corta silêncio quase absoluto. Típico: -40 dB, ou ~6 dB "
            "acima do ruído da sala."
        ),
        "default": -40.0, "min": -80.0, "max": -10.0, "step": 1.0,
        "unit": "dB",
    },
    {
        "name": "min_silence_ms", "type": "int",
        "label": "Silêncio mínimo",
        "description": (
            "Silêncio mais curto que isto (ms) é mantido, como pausa "
            "natural entre frases. Aumente para cortar menos; diminua "
            "para um ritmo mais frenético. Típico: 600 ms."
        ),
        "default": 600, "min": 50, "max": 10000, "step": 50,
        "unit": "ms",
    },
    {
        "name": "padding_before_ms", "type": "int",
        "label": "Respiro antes do corte",
        "description": (
            "Quanto silêncio manter depois da fala anterior, antes de "
            "cortar (ms). 0 = corte seco colado no fim da fala. "
            "Típico: 120 ms."
        ),
        "default": 120, "min": 0, "max": 2000, "step": 10,
        "unit": "ms",
    },
    {
        "name": "padding_after_ms", "type": "int",
        "label": "Respiro depois do corte",
        "description": (
            "Quanto silêncio manter antes da próxima fala (ms). "
            "Costuma ser maior que o respiro anterior: é o ar de "
            "entrada da frase. Típico: 180 ms."
        ),
        "default": 180, "min": 0, "max": 2000, "step": 10,
        "unit": "ms",
    },
    {
        "name": "merge_gap_ms", "type": "int",
        "label": "Juntar cortes próximos",
        "description": (
            "Dois silêncios separados por menos que isto (ms) viram um "
            "corte só, em vez de deixar um microtrecho de ruído entre "
            "eles. Típico: 250 ms."
        ),
        "default": 250, "min": 0, "max": 5000, "step": 50,
        "unit": "ms",
    },
    {
        "name": "mode", "type": "enum",
        "label": "Modo",
        "description": (
            "Ripple remove e puxa a timeline para trás mantendo a "
            "sincronia; lift remove deixando o buraco; só marcar não "
            "remove nada e cria guias onde cortaria, para conferir."
        ),
        "default": "ripple",
        "choices": [
            {"value": "ripple", "label": "Remover e fechar o buraco (ripple)"},
            {"value": "lift", "label": "Remover deixando buraco (lift)"},
            {"value": "markers", "label": "Só marcar com guias"},
        ],
    },
    {
        "name": "only_selected", "type": "bool",
        "label": "Só clipes selecionados",
        "description": (
            "Ligado: só os clipes selecionados na timeline. Desligado: "
            "todos os clipes da sequência ativa. Ligado sem seleção é "
            "erro, nunca 'processa tudo' silencioso."
        ),
        "default": True,
    },
]


def _ms_to_frames(ms, fps):
    return round(ms * fps / 1000.0)


def _plan_removals(ctx, clips, params):
    """Intervalos [start, end) a remover, em frames da timeline.

    Já com respiros aplicados, presos aos limites de cada clipe e com
    cortes próximos fundidos. Não toca na timeline.
    """
    fps = ctx.sequence.fps
    pad_before = _ms_to_frames(params["padding_before_ms"], fps)
    pad_after = _ms_to_frames(params["padding_after_ms"], fps)
    merge_gap = _ms_to_frames(params["merge_gap_ms"], fps)
    min_silence = _ms_to_frames(params["min_silence_ms"], fps)

    removals = []
    for clip in clips:
        intervals = ctx.analysis.silences(
            clip,
            threshold_db=params["threshold_db"],
            min_duration_frames=min_silence,
        )
        for start, end in intervals:
            # Respiro: o corte começa depois do respiro que segue a
            # fala anterior e termina antes do respiro que antecede a
            # próxima fala. Preso aos limites do clipe.
            cut_start = max(clip.start_frame, start + pad_before)
            cut_end = min(clip.end_frame, end - pad_after)
            if cut_end > cut_start:
                removals.append({
                    "clip_id": clip.id,
                    "track_id": clip.track_id,
                    "start_frame": cut_start,
                    "end_frame": cut_end,
                })

    # Funde cortes sobrepostos/próximos na mesma track (clipes vizinhos
    # podem gerar intervalos que se encostam).
    removals.sort(key=lambda r: (r["track_id"], r["start_frame"]))
    merged = []
    for removal in removals:
        if (merged
                and merged[-1]["track_id"] == removal["track_id"]
                and removal["start_frame"] - merged[-1]["end_frame"]
                <= merge_gap):
            merged[-1]["end_frame"] = max(
                merged[-1]["end_frame"], removal["end_frame"])
        else:
            merged.append(dict(removal))
    return merged


def run(ctx, params):
    if params["only_selected"]:
        clips = list(ctx.selection.clips)
        if not clips:
            raise ValueError(
                "Nenhum clipe selecionado. Selecione os clipes com "
                "silêncio para cortar ou desligue 'Só clipes "
                "selecionados'.")
    else:
        clips = list(ctx.sequence.clips)
    clips.sort(key=lambda c: (c.track_id, c.start_frame, c.id))

    removals = _plan_removals(ctx, clips, params)
    fps = ctx.sequence.fps
    total_frames = sum(r["end_frame"] - r["start_frame"] for r in removals)
    result = {
        "script": SCRIPT["id"],
        "dry_run": bool(ctx.dry_run),
        "mode": params["mode"],
        "examined_clips": len(clips),
        "planned_cuts": len(removals),
        "planned_removed_seconds": round(total_frames / fps, 3),
        "cuts": removals,
        "applied": 0,
    }
    ctx.log("%d corte(s) planejado(s), %.2f s de silêncio."
            % (len(removals), total_frames / fps))

    if ctx.dry_run or not removals:
        ctx.progress(1.0)
        return result

    with ctx.transaction(SCRIPT["name"]):
        # Do fim para o começo: remover um trecho não desloca os
        # frames dos cortes anteriores ainda não aplicados.
        for removal in sorted(removals,
                               key=lambda r: r["start_frame"],
                               reverse=True):
            if ctx.cancelled():
                raise RuntimeError(
                    "Cancelado pelo usuário; nenhum corte foi mantido.")
            if params["mode"] == "markers":
                ctx.timeline.add_guide(
                    removal["start_frame"],
                    "silêncio %.2f s" % (
                        (removal["end_frame"] - removal["start_frame"])
                        / fps))
            elif params["mode"] == "lift":
                ctx.timeline.lift_delete(
                    removal["start_frame"], removal["end_frame"],
                    removal["track_id"])
            else:  # ripple: todas as tracks andam juntas (sincronia)
                ctx.timeline.ripple_delete(
                    removal["start_frame"], removal["end_frame"])
            result["applied"] += 1

    ctx.progress(1.0)
    ctx.log("%d corte(s) aplicado(s). Ctrl+Z desfaz todos de uma vez."
            % result["applied"])
    return result
```

### Como usar

1. Selecione os clipes (vídeo+áudio juntos, se forem um par) ou desligue
   "Só clipes selecionados".
2. Rode primeiro em **Só marcar** ou com a prévia (`dry_run`): confira
   os guias/`planned_cuts` e `planned_removed_seconds`. Cortou frase no
   meio? Suba `min_silence_ms` ou baixe `threshold_db` (mais negativo).
   Sobrou silêncio? Faça o contrário, um parâmetro por vez.
3. Rode em **ripple** para a timeline encurtar mantendo sincronia.
   Use **lift** só se quiser manter o tempo total (ex.: sincronizar com
   uma trilha que não pode andar).
4. Não gostou: **Ctrl+Z uma vez** desfaz a execução inteira.

Via MCP, o mesmo script e os mesmos parâmetros (prévia primeiro):

```json
{
  "tool": "script_run",
  "arguments": {
    "script_id": "cut-silence",
    "dry_run": true,
    "params": {
      "threshold_db": -38.0,
      "min_silence_ms": 500,
      "padding_before_ms": 100,
      "padding_after_ms": 200,
      "mode": "ripple",
      "only_selected": true
    }
  }
}
```

**Erros comuns:** "nenhum clipe selecionado" (selecione ou desligue o
parâmetro); corte comendo o começo das palavras (aumente
`padding_after_ms`); corte colado demais (aumente os dois respiros);
ruído de sala virando "fala" que nunca corta (baixe o limiar para
perto do ruído, ex.: de `-40` para `-32` dB — limiar **maior** conta
mais trecho como silêncio).

---

## Exemplo 2 — Reenquadrar seguindo rosto ou mão

**O que faz:** transforma clipe horizontal em vertical (ou outra
proporção) com um recorte que **segue o assunto detectado** — rosto,
mão ou pessoa — gravando keyframes de reenquadramento no clipe. É o
script de biblioteca `reframe-follow`. O modelo de detecção é o da
Fase 15, declarado em `requires`: se ele não estiver baixado, o editor
avisa **antes** de rodar, em vez de falhar no meio.

**O que ele não faz:** não corta o arquivo original (o recorte é
keyframe no clipe, removível), não inventa assunto onde o modelo não
viu nada (ver `fallback`) e não substitui conferência visual: detecção
erra, e o resultado é um ponto de partida editável.

### Parâmetros

| Parâmetro | Tipo | Default | O que muda |
|---|---|---|---|
| `subject` | enum | `face` | O que seguir: `face` (rosto), `hand` (mão — bom para tutorial/desenho) ou `person` (corpo inteiro, recorte mais aberto). |
| `aspect` | enum | `9:16` | Proporção do recorte: `9:16` (Reels/TikTok/Shorts), `4:5`, `1:1`, `16:9`. |
| `zoom` | float | `1.0` | `1.0` usa a maior altura/largura possível na proporção; maior aproxima o recorte no assunto (menos contexto, mais risco de cortar gesto). |
| `smoothing` | float `0..0.98` | `0.85` | Suavização do movimento da câmera. Perto de `1`: câmera lenta e estável, pode atrasar atrás do assunto. Perto de `0`: segue cada tremida da detecção. |
| `sample_every_frames` | int | `6` | De quantos em quantos frames o modelo procura o assunto. Menor = mais preciso e mais lento; `1` é frame a frame. |
| `min_move_pct` | float (%) | `0.5` | Só grava keyframe novo se o centro andou pelo menos isto (% da largura). Evita centenas de keyframes quase iguais. |
| `fallback` | enum | `last` | Quando o modelo não vê o assunto: `last` mantém a última posição conhecida; `center` volta para o centro do quadro. |
| `model` | string | `auto` | Modelo de detecção a usar; `auto` deixa o editor escolher o modelo instalado para o assunto. Nome explícito só para quem instalou mais de um. |
| `only_selected` | bool | `true` | Só os clipes selecionados, ou todos os da sequência ativa. |

### Código completo

```python
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Reenquadrar o clipe seguindo rosto/mão/pessoa detectada por IA."""

SCRIPT = {
    "id": "reframe-follow",
    "name": "Reenquadrar seguindo o assunto",
    "description": (
        "Cria um recorte na proporção escolhida (ex.: 9:16) que segue "
        "o rosto, a mão ou a pessoa detectada no clipe, gravando "
        "keyframes editáveis. Não altera o arquivo original."
    ),
    "category": "Enquadramento",
    "version": "1.0.0",
    "author": "mcplive contributors",
    # O editor confere/baixa o modelo antes de rodar (Fase 15).
    "requires": ["model:subject-detection"],
    "destructive": False,
}

PARAMS = [
    {
        "name": "subject", "type": "enum",
        "label": "Seguir",
        "description": (
            "O que o recorte acompanha: rosto (fala para a câmera), "
            "mão (tutorial, desenho, instrumento) ou pessoa inteira "
            "(recorte mais aberto, corpo todo)."
        ),
        "default": "face",
        "choices": [
            {"value": "face", "label": "Rosto"},
            {"value": "hand", "label": "Mão"},
            {"value": "person", "label": "Pessoa inteira"},
        ],
    },
    {
        "name": "aspect", "type": "enum",
        "label": "Proporção do recorte",
        "description": (
            "Proporção final do enquadramento. 9:16 para "
            "Reels/TikTok/Shorts, 4:5 ou 1:1 para feed, 16:9 para "
            "reenquadrar dentro do próprio horizontal."
        ),
        "default": "9:16",
        "choices": [
            {"value": "9:16", "label": "9:16 (vertical)"},
            {"value": "4:5", "label": "4:5 (feed)"},
            {"value": "1:1", "label": "1:1 (quadrado)"},
            {"value": "16:9", "label": "16:9 (horizontal)"},
        ],
    },
    {
        "name": "zoom", "type": "float",
        "label": "Zoom do recorte",
        "description": (
            "1.0 usa o maior recorte possível na proporção; valores "
            "maiores aproximam no assunto, com menos contexto e mais "
            "risco de cortar gestos. Típico: 1.0 a 1.3."
        ),
        "default": 1.0, "min": 1.0, "max": 3.0, "step": 0.05,
        "unit": "x",
    },
    {
        "name": "smoothing", "type": "float",
        "label": "Suavização da câmera",
        "description": (
            "Perto de 1 a câmera anda devagar e estável, mas pode "
            "atrasar atrás do assunto; perto de 0 ela segue cada "
            "tremida da detecção. Típico: 0.85."
        ),
        "default": 0.85, "min": 0.0, "max": 0.98, "step": 0.01,
    },
    {
        "name": "sample_every_frames", "type": "int",
        "label": "Detectar a cada (frames)",
        "description": (
            "De quantos em quantos frames o modelo procura o assunto. "
            "Menor é mais preciso e mais lento; 1 é frame a frame. "
            "Típico: 6."
        ),
        "default": 6, "min": 1, "max": 120, "step": 1,
        "unit": "frames",
    },
    {
        "name": "min_move_pct", "type": "float",
        "label": "Movimento mínimo p/ keyframe",
        "description": (
            "Só grava keyframe novo se o centro do recorte andou pelo "
            "menos isto (% da largura do quadro). Evita centenas de "
            "keyframes quase iguais. Típico: 0.5%."
        ),
        "default": 0.5, "min": 0.0, "max": 10.0, "step": 0.1,
        "unit": "%",
    },
    {
        "name": "fallback", "type": "enum",
        "label": "Se não detectar o assunto",
        "description": (
            "Manter a última posição conhecida (câmera espera o "
            "assunto voltar) ou voltar para o centro do quadro."
        ),
        "default": "last",
        "choices": [
            {"value": "last", "label": "Manter última posição"},
            {"value": "center", "label": "Voltar ao centro"},
        ],
    },
    {
        "name": "model", "type": "string",
        "label": "Modelo de detecção",
        "description": (
            "'auto' usa o modelo instalado para o assunto escolhido. "
            "Só informe um nome se tiver mais de um modelo instalado "
            "e quiser forçar um deles."
        ),
        "default": "auto",
    },
    {
        "name": "only_selected", "type": "bool",
        "label": "Só clipes selecionados",
        "description": (
            "Ligado: só os clipes selecionados na timeline. Desligado: "
            "todos os clipes da sequência ativa."
        ),
        "default": True,
    },
]

_ASPECTS = {"9:16": 9 / 16, "4:5": 4 / 5, "1:1": 1.0, "16:9": 16 / 9}


def _crop_size(seq_w, seq_h, aspect, zoom):
    """Tamanho do recorte normalizado (0..1) e zoom resultante.

    O recorte é o maior retângulo na proporção pedida que cabe no
    quadro, encolhido pelo ``zoom``. Devolve (largura, altura, scale)
    com largura/altura normalizadas pelo tamanho da sequência.
    """
    crop_h = min(float(seq_h), seq_w / aspect) / zoom
    crop_w = crop_h * aspect
    if crop_w > seq_w:  # proporção mais larga que o quadro
        crop_w = float(seq_w) / zoom
        crop_h = crop_w / aspect
    return crop_w / seq_w, crop_h / seq_h, zoom


def _clamp_center(value, crop_span):
    """Centro preso para o recorte nunca sair do quadro."""
    half = crop_span / 2.0
    return min(max(value, half), 1.0 - half)


def _keyframes_for_clip(ctx, clip, params):
    """Plano de keyframes de um clipe. Não toca na timeline."""
    seq = ctx.sequence
    aspect = _ASPECTS[params["aspect"]]
    crop_w, crop_h, scale = _crop_size(
        seq.width, seq.height, aspect, params["zoom"])
    detections = ctx.analysis.track_subject(
        clip,
        subject=params["subject"],
        model=params["model"],
        sample_every_frames=params["sample_every_frames"],
    )
    duration = clip.end_frame - clip.start_frame
    by_frame = {d["frame"]: d for d in detections}

    alpha = 1.0 - params["smoothing"]  # peso da detecção nova
    min_move = params["min_move_pct"] / 100.0
    center_x, center_y = 0.5, 0.5
    seen = 0
    samples = 0
    keyframes = []

    frame = 0
    while frame < duration:
        samples += 1
        detection = by_frame.get(frame)
        if detection is not None:
            seen += 1
            target_x = _clamp_center(
                detection["x"] + detection["w"] / 2.0, crop_w)
            target_y = _clamp_center(
                detection["y"] + detection["h"] / 2.0, crop_h)
            # Média exponencial: a câmera persegue o alvo sem pular
            # a cada tremida da detecção.
            center_x += alpha * (target_x - center_x)
            center_y += alpha * (target_y - center_y)
        elif params["fallback"] == "center":
            center_x += alpha * (0.5 - center_x)
            center_y += alpha * (0.5 - center_y)
        # fallback "last": sem detecção, a câmera simplesmente espera.

        if (not keyframes
                or abs(center_x - keyframes[-1]["x"]) >= min_move
                or abs(center_y - keyframes[-1]["y"]) >= min_move):
            keyframes.append({
                "frame": frame,
                "x": round(center_x, 4),
                "y": round(center_y, 4),
                "scale": scale,
            })
        frame += params["sample_every_frames"]

    # Keyframe final no último frame: o recorte não "volta" sozinho
    # depois da última amostra.
    if keyframes and keyframes[-1]["frame"] != duration - 1:
        last = dict(keyframes[-1])
        last["frame"] = duration - 1
        keyframes.append(last)

    return {
        "clip_id": clip.id,
        "clip_name": clip.name,
        "detected_pct": round(100.0 * seen / max(1, samples), 1),
        "keyframes": keyframes,
    }


def run(ctx, params):
    if params["only_selected"]:
        clips = list(ctx.selection.clips)
        if not clips:
            raise ValueError(
                "Nenhum clipe selecionado. Selecione o clipe para "
                "reenquadrar ou desligue 'Só clipes selecionados'.")
    else:
        clips = list(ctx.sequence.clips)
    clips.sort(key=lambda c: (c.track_id, c.start_frame, c.id))

    plans = []
    for index, clip in enumerate(clips):
        if ctx.cancelled():
            raise RuntimeError("Cancelado pelo usuário antes de editar.")
        ctx.progress(index / max(1, len(clips)))
        plan = _keyframes_for_clip(ctx, clip, params)
        if plan["detected_pct"] == 0.0:
            # Recorte parado no centro fingindo que seguiu alguém é
            # pior que erro claro: avise e não aplique neste clipe.
            ctx.log("'%s': assunto não detectado em nenhum frame; "
                    "clipe pulado. Confira 'Seguir' e o modelo."
                    % clip.name)
            continue
        plans.append(plan)

    result = {
        "script": SCRIPT["id"],
        "dry_run": bool(ctx.dry_run),
        "subject": params["subject"],
        "aspect": params["aspect"],
        "examined_clips": len(clips),
        "planned": [{
            "clip_id": p["clip_id"],
            "clip_name": p["clip_name"],
            "detected_pct": p["detected_pct"],
            "keyframe_count": len(p["keyframes"]),
        } for p in plans],
        "applied": 0,
    }

    if ctx.dry_run or not plans:
        ctx.progress(1.0)
        return result

    clips_by_id = {c.id: c for c in clips}
    with ctx.transaction(SCRIPT["name"]):
        for plan in plans:
            if ctx.cancelled():
                raise RuntimeError(
                    "Cancelado pelo usuário; nenhum reenquadramento "
                    "foi mantido.")
            clips_by_id[plan["clip_id"]].set_reframe_keyframes(
                params["aspect"], plan["keyframes"])
            result["applied"] += 1

    ctx.progress(1.0)
    ctx.log("%d clipe(s) reenquadrado(s). Ctrl+Z desfaz tudo de uma vez."
            % result["applied"])
    return result
```

### Como usar

1. Selecione o clipe horizontal e rode a prévia (`dry_run`): confira
   `detected_pct` (abaixo de ~70% o assunto some demais — tente
   `subject: person`, outro modelo ou `sample_every_frames` menor) e
   `keyframe_count` (centenas = suba `min_move_pct` ou `smoothing`).
2. Aplique e assista: câmera atrasada atrás do rosto → baixe
   `smoothing` (ex.: `0.85` → `0.6`); câmera tremendo → suba.
   Assunto cortado na borda → baixe `zoom` para `1.0` ou troque para
   `person`. Mão saindo do quadro em tutorial → `subject: hand` com
   `zoom: 1.0`.
3. Ajuste keyframes na mão onde o modelo errou — são keyframes normais
   do clipe. Ctrl+Z uma vez desfaz a execução inteira se preferir
   recomeçar com outros parâmetros.

Via MCP, mesmos parâmetros:

```json
{
  "tool": "script_run",
  "arguments": {
    "script_id": "reframe-follow",
    "dry_run": false,
    "params": {
      "subject": "hand",
      "aspect": "9:16",
      "zoom": 1.1,
      "smoothing": 0.7,
      "fallback": "last",
      "only_selected": true
    }
  }
}
```

**Erros comuns:** `detected_pct: 0` (assunto errado para o conteúdo,
modelo não baixado ou clipe sem imagem); recorte parado no canto
(assunto fora do alcance do recorte com aquele `zoom` — o centro é
preso para o recorte nunca sair do quadro); keyframes demais deixando
o projeto pesado (suba `min_move_pct`/`sample_every_frames`).

---

## Exemplo 3 — Script do usuário do zero

Script pessoal não precisa de build nem de revisão: é uma pasta com um
`.py` seguindo o mesmo contrato, colocada na pasta de scripts do
usuário. Este exemplo cria **guias de capítulo** no início de cada
clipe longo da timeline — útil para marcar os assuntos de um vídeo
antes de exportar a lista de capítulos.

### Passo a passo

1. Copie o modelo
   [`data/scripts/_template/`](../../data/scripts/_template/README.md)
   para a pasta de scripts do usuário, com o nome do seu script.
   O caminho exato dessa pasta é definido pelo host de scripts
   (confirmar na integração; o esperado é a pasta de dados do
   aplicativo — algo como `~/.local/share/<app>/scripts/` no Linux,
   com equivalente no Windows/macOS):

   ```text
   <pasta-de-scripts-do-usuário>/
     capitulos-dos-clipes/
       script.py      <- o código abaixo
   ```

2. Cole o código abaixo em `script.py`, trocando autor e o que quiser.
3. Reabra a lista de scripts no editor: **Capítulos dos clipes**
   aparece com os parâmetros abaixo, igual a um script da biblioteca.
4. Selecione os clipes (ou desligue "Só clipes selecionados"), rode a
   prévia, confira os capítulos planejados e aplique. Ctrl+Z desfaz
   todos os guias de uma vez.

### Parâmetros

| Parâmetro | Tipo | Default | O que muda |
|---|---|---|---|
| `prefix` | string | `Capítulo` | Texto antes do número/nome em cada guia. |
| `min_duration_s` | float (s) | `5.0` | Clipe mais curto que isto não vira capítulo (corte de respiro, insert etc.). |
| `numbered` | bool | `true` | Numera os capítulos (`Capítulo 1 - ...`, `Capítulo 2 - ...`). |
| `only_selected` | bool | `false` | Só os selecionados, ou a sequência inteira (default aqui é a sequência: capítulo é do vídeo todo). |

### Código completo

```python
# SPDX-FileCopyrightText: 2026 Seu Nome
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Guias de capítulo no início de cada clipe longo da timeline."""

SCRIPT = {
    "id": "capitulos-dos-clipes",
    "name": "Capítulos dos clipes",
    "description": (
        "Cria um guia de capítulo no início de cada clipe com pelo "
        "menos a duração mínima. Não altera clipe nenhum; só adiciona "
        "guias, e um Ctrl+Z remove todos."
    ),
    "category": "Organização",
    "version": "0.1.0",
    "author": "Seu Nome",
    "requires": [],
    "destructive": False,
}

PARAMS = [
    {
        "name": "prefix", "type": "string",
        "label": "Prefixo do capítulo",
        "description": (
            "Texto que abre o nome de cada guia, antes do número e do "
            "nome do clipe. Ex.: 'Capítulo', 'Parte', 'Assunto'."
        ),
        "default": "Capítulo",
    },
    {
        "name": "min_duration_s", "type": "float",
        "label": "Duração mínima do clipe",
        "description": (
            "Clipe mais curto que isto (segundos) não vira capítulo: "
            "serve para pular insert, respiro e corte de transição. "
            "0 marca todos. Típico: 5 s."
        ),
        "default": 5.0, "min": 0.0, "max": 3600.0, "step": 1.0,
        "unit": "s",
    },
    {
        "name": "numbered", "type": "bool",
        "label": "Numerar capítulos",
        "description": (
            "Ligado: 'Capítulo 1 - nome', 'Capítulo 2 - nome'... "
            "Desligado: só prefixo e nome do clipe."
        ),
        "default": True,
    },
    {
        "name": "only_selected", "type": "bool",
        "label": "Só clipes selecionados",
        "description": (
            "Ligado: só os clipes selecionados. Desligado (default): "
            "a sequência ativa inteira, porque capítulo é do vídeo "
            "todo."
        ),
        "default": False,
    },
]


def run(ctx, params):
    prefix = params["prefix"].strip()
    if not prefix:
        raise ValueError("O prefixo do capítulo não pode ser vazio.")

    if params["only_selected"]:
        clips = list(ctx.selection.clips)
        if not clips:
            raise ValueError(
                "Nenhum clipe selecionado. Selecione os clipes ou "
                "desligue 'Só clipes selecionados'.")
    else:
        clips = list(ctx.sequence.clips)
    # Ordem da timeline, não ordem de seleção: capítulo segue o vídeo.
    clips.sort(key=lambda c: (c.start_frame, c.track_id, c.id))

    min_frames = round(params["min_duration_s"] * ctx.sequence.fps)
    chapters = []
    for clip in clips:
        if clip.end_frame - clip.start_frame < min_frames:
            continue
        number = len(chapters) + 1
        if params["numbered"]:
            name = "%s %d - %s" % (prefix, number, clip.name)
        else:
            name = "%s - %s" % (prefix, clip.name)
        chapters.append({"frame": clip.start_frame, "name": name})

    result = {
        "script": SCRIPT["id"],
        "dry_run": bool(ctx.dry_run),
        "examined_clips": len(clips),
        "planned_chapters": chapters,
        "applied": 0,
    }
    ctx.log("%d capítulo(s) planejado(s) de %d clipe(s)."
            % (len(chapters), len(clips)))

    if ctx.dry_run or not chapters:
        ctx.progress(1.0)
        return result

    with ctx.transaction(SCRIPT["name"]):
        for chapter in chapters:
            if ctx.cancelled():
                raise RuntimeError(
                    "Cancelado pelo usuário; nenhum guia foi mantido.")
            ctx.timeline.add_guide(chapter["frame"], chapter["name"])
            result["applied"] += 1

    ctx.progress(1.0)
    return result
```

### Do script pessoal para a biblioteca

Funcionou e serve para mais gente? O caminho é o do
[README do modelo](../../data/scripts/_template/README.md): mover a
pasta para `data/scripts/<id>/`, completar a documentação de cada
parâmetro, ligar o `CMakeLists.txt` na integração e passar pelo
checklist (dry_run, undo de um passo, cancelamento, erros claros).
Nada no código muda — é o mesmo contrato nos dois lugares, e o script
passa a ser chamável via MCP com os mesmos parâmetros:

```json
{
  "tool": "script_run",
  "arguments": {
    "script_id": "capitulos-dos-clipes",
    "dry_run": true,
    "params": { "prefix": "Parte", "min_duration_s": 10.0 }
  }
}
```

---

## Conferindo um script antes de confiar nele

Vale para os três exemplos e para qualquer script novo:

1. **Prévia primeiro** (`dry_run` ou modo "só marcar"): o plano bate
   com o que você esperava — quantidade, tempos, `detected_pct`?
2. **Aplique e desfaça:** um Ctrl+Z tem que reverter a execução
   inteira. Se sobrar resto, o script editou fora da transação.
3. **Cancele no meio** de uma execução longa: nada pode ficar aplicado
   pela metade.
4. **Rode sem seleção** com "só selecionados" ligado: tem que dar erro
   claro, nunca processar a sequência inteira em silêncio.
5. **Parâmetros nos limites** (mínimo e máximo de cada um): sem erro
   cru, sem resultado absurdo sem aviso no log.

## Pendências de integração (para quem ligar a Fase 18)

- Confirmar os nomes finais do contrato (`ctx`, métodos de
  `ctx.timeline`/`ctx.analysis`, `set_reframe_keyframes`) contra o
  host de scripts implementado, e atualizar modelo + exemplos juntos
  se algo mudar.
- Confirmar o nome da tool MCP de execução de script e o caminho real
  da pasta de scripts do usuário em cada sistema; substituir os
  placeholders marcados acima.
- Ligar `data/scripts/_template/` (e cada script da biblioteca) ao
  build com `add_subdirectory(...)` em `data/scripts/CMakeLists.txt`
  — fora deste documento de propósito, para não conflitar com os
  agentes paralelos da fase.
- Os scripts `cut-silence` e `reframe-follow` dos Exemplos 1 e 2 são
  a referência de comportamento/parâmetros para as implementações da
  biblioteca; se a implementação divergir de um default ou nome de
  parâmetro, a divergência se resolve aqui e no código, no mesmo
  commit.
