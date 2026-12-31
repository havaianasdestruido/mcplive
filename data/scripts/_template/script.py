# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Modelo comentado de script novo do mcplive (Fase 18).

COMO USAR ESTE MODELO
---------------------
1. Copie a pasta ``data/scripts/_template/`` para uma pasta com o nome do
   seu script (ex.: ``data/scripts/meu-script/`` para um script da
   biblioteca, ou para a pasta de scripts do usuário — ver o README.md
   ao lado deste arquivo).
2. Renomeie ``script.py`` se quiser (ex.: ``meu_script.py``); o que
   identifica o script é o campo ``id`` de ``SCRIPT``, não o nome do
   arquivo.
3. Preencha ``SCRIPT`` (metadados), ``PARAMS`` (parâmetros configuráveis
   que a interface mostra e que o MCP aceita com os mesmos nomes) e o
   corpo de ``run()``.
4. Apague os comentários de orientação que não fizerem sentido no seu
   script, mas mantenha a documentação de cada parâmetro: é ela que a
   interface exibe para o usuário.

CONTRATO (resumo — detalhes em ``dev-docs/scripts/examples.md``)
----------------------------------------------------------------
* O editor importa este módulo, lê ``SCRIPT`` e ``PARAMS`` para montar a
  tela de parâmetros e, quando o usuário confirma (ou quando um agente
  chama o mesmo script via MCP), chama ``run(ctx, params)``.
* ``params`` é um ``dict`` já validado contra ``PARAMS``: todo parâmetro
  declarado está presente, com o tipo certo e dentro dos limites. Mesmo
  assim, valide de novo o que for crítico (defesa em profundidade), como
  faz ``validate_params()`` abaixo.
* ``ctx`` é o acesso ao editor: projeto, timeline, seleção, log,
  progresso, cancelamento e transação (undo). NUNCA edite a timeline
  fora de ``ctx.transaction(...)``: a transação é o que garante que a
  execução inteira vire UM passo de undo (Ctrl+Z) e que uma exceção no
  meio do caminho desfaça tudo (rollback), sem deixar o projeto pela
  metade.
* Se ``ctx.dry_run`` for verdadeiro, o script só planeja: calcula o que
  faria, devolve o plano no resultado e NÃO altera nada. É assim que a
  interface mostra a prévia e que o MCP testa sem mutar.
* Tempos na timeline são sempre frames inteiros (``start_frame``,
  ``end_frame``...), nunca segundos em ponto flutuante. Converta
  milissegundos/segundos para frames uma única vez, usando
  ``ctx.sequence.fps``, como nos exemplos.
* Devolva um ``dict`` JSON-serializável (str/int/float/bool/list/dict):
  é o que a interface resume para o usuário e o que o MCP devolve para
  o agente. Nada de objetos do editor no retorno.
* Erro esperado (nada selecionado, parâmetro inválido, modelo de IA
  ausente) = levantar ``ValueError``/``RuntimeError`` com mensagem clara
  em português. O editor mostra a mensagem e o traceback num painel, sem
  derrubar o editor; a transação aberta sofre rollback.
"""

# ---------------------------------------------------------------------------
# 1. Metadados do script
# ---------------------------------------------------------------------------
# ``id``: identificador estável, minúsculas com hífen, único na biblioteca.
#   É o nome usado pelo MCP e por presets salvos — depois de publicado,
#   NÃO mude o id (quebraria presets e chamadas de agentes).
# ``name``/``description``: texto que o usuário lê na lista de scripts.
#   Escreva o que o script FAZ e o que ele ALTERA, em uma ou duas frases.
# ``category``: agrupa na interface (ex.: "Áudio", "Enquadramento",
#   "Organização"). Reuse uma categoria existente antes de criar outra.
# ``version``: incremente quando mudar comportamento ou parâmetros;
#   presets antigos são migrados/avisados a partir dela.
# ``requires``: dependências declaradas, para o editor avisar ANTES de
#   rodar em vez de falhar no meio. Exemplos: "model:face-detection"
#   (modelo de IA da Fase 15), "ffmpeg". Lista vazia = só o editor.
# ``destructive``: True se o script remove/move clipes (a interface pede
#   confirmação e sugere dry_run antes). False para script que só lê ou
#   só adiciona marcadores/efeitos.
SCRIPT = {
    "id": "meu-script",
    "name": "Meu script (troque este nome)",
    "description": (
        "Descreva em uma ou duas frases o que o script faz, o que ele "
        "altera na timeline e o que ele NÃO faz."
    ),
    "category": "Organização",
    "version": "0.1.0",
    "author": "Seu nome",
    "requires": [],
    "destructive": False,
}

# ---------------------------------------------------------------------------
# 2. Parâmetros configuráveis
# ---------------------------------------------------------------------------
# Cada item de PARAMS vira um controle na interface E um argumento no MCP,
# com o MESMO nome — humano e agente configuram a mesma coisa.
#
# Campos de cada parâmetro:
#   name        nome em código (snake_case), estável depois de publicado
#   type        "float" | "int" | "bool" | "enum" | "string"
#   label       rótulo curto exibido na interface
#   description explicação completa: o que muda se aumentar/diminuir,
#               com unidade e um valor típico. É a documentação do
#               parâmetro — não economize aqui.
#   default     valor inicial (obrigatório; é o que o dry_run usa se o
#               usuário não mexer em nada)
#   min/max     limites para float/int (a interface e o MCP recusam fora)
#   step        passo do controle deslizante/spinbox (float/int)
#   unit        unidade exibida ("dB", "ms", "s", "%"...) ou None
#   choices     para "enum": lista de {"value": ..., "label": ...};
#               o script recebe o ``value``, o usuário lê o ``label``
#
# Regra de ouro: todo número mágico do seu algoritmo vira parâmetro com
# default sensato. Script bom é script que o usuário ajusta sem editar
# código.
PARAMS = [
    {
        "name": "min_duration_s",
        "type": "float",
        "label": "Duração mínima",
        "description": (
            "Só considera clipes com pelo menos esta duração, em "
            "segundos. Aumente para ignorar clipes curtos; 0 considera "
            "todos. Valor típico: 2 s."
        ),
        "default": 2.0,
        "min": 0.0,
        "max": 600.0,
        "step": 0.5,
        "unit": "s",
    },
    {
        "name": "mode",
        "type": "enum",
        "label": "Modo",
        "description": (
            "O que fazer com cada clipe encontrado: só marcar com um "
            "guia na timeline, ou também registrar no log. Comece por "
            "'marcar' para conferir antes de qualquer edição destrutiva."
        ),
        "default": "mark",
        "choices": [
            {"value": "mark", "label": "Marcar com guia"},
            {"value": "log_only", "label": "Só registrar no log"},
        ],
    },
    {
        "name": "only_selected",
        "type": "bool",
        "label": "Só clipes selecionados",
        "description": (
            "Ligado: processa apenas os clipes selecionados na "
            "timeline. Desligado: processa todos os clipes da sequência "
            "ativa. Se estiver ligado e nada estiver selecionado, o "
            "script para com um aviso em vez de processar tudo."
        ),
        "default": True,
    },
]


def validate_params(params):
    """Valida ``params`` contra PARAMS e devolve uma cópia normalizada.

    O editor já valida antes de chamar ``run()``; repetir aqui protege o
    script quando ele é chamado por outro caminho (teste, outro script)
    e documenta, num lugar só, o que é um parâmetro aceitável.

    Levanta ``ValueError`` com mensagem legível para o usuário — nunca
    deixe um ``KeyError``/``TypeError`` cru vazar para a interface.
    """
    known = {p["name"]: p for p in PARAMS}
    unknown = sorted(set(params) - set(known))
    if unknown:
        raise ValueError(
            "Parâmetro(s) desconhecido(s): %s. Válidos: %s."
            % (", ".join(unknown), ", ".join(sorted(known)))
        )

    normalized = {}
    for name, spec in known.items():
        value = params.get(name, spec["default"])
        if spec["type"] == "enum":
            allowed = [c["value"] for c in spec["choices"]]
            if value not in allowed:
                raise ValueError(
                    "Parâmetro '%s' deve ser um de %s; recebido: %r."
                    % (name, allowed, value)
                )
        elif spec["type"] in ("float", "int"):
            # bool é subclasse de int em Python: rejeite explicitamente.
            if isinstance(value, bool) or not isinstance(value, (int, float)):
                raise ValueError(
                    "Parâmetro '%s' deve ser número; recebido: %r."
                    % (name, value)
                )
            value = float(value) if spec["type"] == "float" else int(value)
            if "min" in spec and value < spec["min"]:
                raise ValueError(
                    "Parâmetro '%s' abaixo do mínimo %s: %s."
                    % (name, spec["min"], value)
                )
            if "max" in spec and value > spec["max"]:
                raise ValueError(
                    "Parâmetro '%s' acima do máximo %s: %s."
                    % (name, spec["max"], value)
                )
        elif spec["type"] == "bool":
            if not isinstance(value, bool):
                raise ValueError(
                    "Parâmetro '%s' deve ser verdadeiro/falso; "
                    "recebido: %r." % (name, value)
                )
        elif spec["type"] == "string":
            if not isinstance(value, str):
                raise ValueError(
                    "Parâmetro '%s' deve ser texto; recebido: %r."
                    % (name, value)
                )
        normalized[name] = value
    return normalized


def _target_clips(ctx, only_selected):
    """Clipes que o script vai processar, já ordenados na timeline.

    Ordenar por (track, início) deixa o resultado determinístico — o
    mesmo projeto com os mesmos parâmetros produz o mesmo plano, o que
    importa para dry_run, testes e para o agente conferir o resultado.
    """
    if only_selected:
        clips = list(ctx.selection.clips)
        if not clips:
            raise ValueError(
                "Nenhum clipe selecionado. Selecione ao menos um clipe "
                "na timeline ou desligue 'Só clipes selecionados'."
            )
    else:
        clips = list(ctx.sequence.clips)
    return sorted(clips, key=lambda c: (c.track_id, c.start_frame, c.id))


def run(ctx, params):
    """Ponto de entrada chamado pelo editor (e pelo MCP, igualzinho).

    ``ctx`` (contrato proposto da Fase 18):
      ctx.sequence          sequência ativa (fps, width, height, clips)
      ctx.selection.clips   clipes selecionados na timeline
      ctx.dry_run           True = só planejar, não alterar nada
      ctx.log(msg)          linha no painel de log do script
      ctx.progress(frac)    progresso 0.0..1.0 (barra na interface)
      ctx.cancelled()       True se o usuário pediu para cancelar;
                            confira em laços longos e pare limpo
      ctx.transaction(nome) context manager: tudo dentro vira UM passo
                            de undo; exceção = rollback completo

    Devolve um dict JSON-serializável resumindo o que foi feito (ou o
    que SERIA feito, em dry_run).
    """
    params = validate_params(params)
    fps = ctx.sequence.fps
    if fps <= 0:
        raise ValueError("Sequência sem fps válido; abra um projeto primeiro.")
    min_frames = round(params["min_duration_s"] * fps)

    # --- Fase 1: planejar (sem tocar na timeline) -----------------------
    # Calcule o plano inteiro antes de editar. Se algo der errado aqui,
    # nada foi alterado; e o dry_run é só devolver este plano.
    clips = _target_clips(ctx, params["only_selected"])
    plan = []
    for index, clip in enumerate(clips):
        if ctx.cancelled():
            raise RuntimeError("Cancelado pelo usuário antes de editar.")
        ctx.progress(index / max(1, len(clips)))
        duration = clip.end_frame - clip.start_frame
        if duration < min_frames:
            continue
        plan.append(
            {
                "clip_id": clip.id,
                "clip_name": clip.name,
                "start_frame": clip.start_frame,
                "duration_frames": duration,
            }
        )

    result = {
        "script": SCRIPT["id"],
        "dry_run": bool(ctx.dry_run),
        "examined_clips": len(clips),
        "planned": plan,
        "applied": 0,
    }
    ctx.log(
        "%d clipe(s) examinado(s), %d no plano."
        % (len(clips), len(plan))
    )

    # --- Fase 2: aplicar (ou não, em dry_run / log_only) ----------------
    if ctx.dry_run or params["mode"] == "log_only":
        # Nada é alterado: a interface/MCP mostra o plano e o usuário
        # decide se roda de verdade.
        ctx.progress(1.0)
        return result

    # Tudo que altera a timeline fica dentro da transação: um Ctrl+Z
    # desfaz a execução inteira, e uma exceção no meio faz rollback.
    with ctx.transaction(SCRIPT["name"]):
        for item in plan:
            if ctx.cancelled():
                # Levantar dentro da transação = rollback do que já foi
                # aplicado nesta execução. Nunca retorne "pela metade"
                # sem avisar: ou aplica tudo, ou nada.
                raise RuntimeError(
                    "Cancelado pelo usuário; nenhuma alteração foi mantida."
                )
            # TROQUE pelas suas edições. Exemplos de operações:
            #   ctx.timeline.add_guide(frame, name)
            #   ctx.timeline.split_clip(clip_id, frame)
            #   ctx.timeline.ripple_delete(start_frame, end_frame)
            #   clip.set_transform_keyframes([...])
            ctx.timeline.add_guide(item["start_frame"], item["clip_name"])
            result["applied"] += 1

    ctx.progress(1.0)
    ctx.log("%d guia(s) criado(s). Ctrl+Z desfaz tudo de uma vez."
            % result["applied"])
    return result


if __name__ == "__main__":
    # Rodar fora do editor serve só para conferir metadados/parâmetros:
    #   python3 script.py
    # A edição de verdade exige o ctx que o editor injeta em run().
    defaults = validate_params({})
    print(SCRIPT["id"], SCRIPT["version"], "-", SCRIPT["name"])
    for spec in PARAMS:
        print("  %-16s = %r" % (spec["name"], defaults[spec["name"]]))
    print("OK: parâmetros padrão válidos. Rode pelo editor para editar.")
