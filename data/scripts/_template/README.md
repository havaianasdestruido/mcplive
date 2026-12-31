<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Modelo de script novo (`_template`)

Ponto de partida comentado para criar um script Python da Fase 18 do
mcplive: script que roda **dentro do editor**, com parâmetros
configuráveis na interface, documentação de cada parâmetro, undo de um
passo só e os mesmos parâmetros quando chamado via MCP.

Exemplos completos e comentados (cortar silêncios, reenquadrar seguindo
rosto/mão e um script do usuário do zero) estão em
[`dev-docs/scripts/examples.md`](../../../dev-docs/scripts/examples.md).

> **Estado do contrato:** a API `ctx`/`SCRIPT`/`PARAMS`/`run()` descrita
> aqui é o contrato proposto nesta fase. Antes de publicar um script na
> biblioteca, confira se o host de scripts já implementou exatamente
> estes nomes; se algum nome mudar na integração, ajuste o script e este
> modelo juntos.

## O que tem nesta pasta

| Arquivo | Para quê |
|---|---|
| `script.py` | O modelo em si: metadados, parâmetros documentados, validação, plano → dry_run → transação (undo), progresso, cancelamento e retorno JSON. Comentado em pt-BR, linha a linha onde importa. |
| `README.md` | Este passo a passo e o checklist de publicação. |
| `CMakeLists.txt` | Regra de instalação pronta para o integrador ligar (ver "Publicar na biblioteca"). |

## Criar um script da biblioteca

1. Copie esta pasta para `data/scripts/<id-do-script>/`
   (ex.: `data/scripts/cut-silence/`). O `id` em `SCRIPT` deve ser o
   mesmo nome da pasta: minúsculas, hífen, sem espaço/acento.
2. Renomeie `script.py` para algo descritivo se quiser
   (ex.: `cut_silence.py`) e ajuste o `CMakeLists.txt` copiado.
3. Preencha `SCRIPT`: nome e descrição pensando em quem lê a lista de
   scripts sem conhecer o código — o que faz, o que altera, o que não
   faz. Declare em `requires` qualquer modelo de IA/ferramenta externa
   e marque `destructive: True` se remover ou mover clipes.
4. Declare em `PARAMS` **todo** número/decisão do algoritmo, cada um
   com `label`, `description` completa (o que acontece se aumentar ou
   diminuir, unidade, valor típico), `default` sensato e `min`/`max`.
   Parâmetro sem documentação não entra na biblioteca.
5. Implemente `run(ctx, params)` em duas fases, como no modelo:
   primeiro o **plano** (sem tocar na timeline), depois a **aplicação**
   dentro de `with ctx.transaction(...)`. Respeite `ctx.dry_run`,
   confira `ctx.cancelled()` em laços longos, reporte `ctx.progress()`
   e devolva um `dict` JSON-serializável.
6. Teste fora do editor o que der: `python3 script.py` valida os
   parâmetros padrão. Dentro do editor, teste nesta ordem: dry_run →
   aplicar → Ctrl+Z (tem que desfazer tudo de uma vez) → aplicar de
   novo → cancelar no meio (nada pode ficar pela metade).

## Criar um script do usuário (sem recompilar)

O mesmo modelo serve para script pessoal: copie a pasta para a pasta de
scripts do usuário que o editor vigia, edite e reabra a lista de
scripts — sem build, sem reiniciar o projeto. O caminho exato dessa
pasta é definido pelo host de scripts (confirmar na integração; o
esperado é a pasta de dados do aplicativo, algo como
`~/.local/share/<app>/scripts/` no Linux, com equivalente no
Windows/macOS). Script do usuário segue o mesmo contrato e as mesmas
regras de transação/dry_run; o que muda é só onde ele mora e que ele
não passa pela revisão da biblioteca.

Um script do usuário completo, do zero, está no Exemplo 3 de
`dev-docs/scripts/examples.md`.

## Publicar na biblioteca (integração)

Esta pasta **não** está ligada ao build ainda, de propósito: vários
agentes da Fase 18 mexem em `data/scripts/` ao mesmo tempo e o arquivo
compartilhado `data/scripts/CMakeLists.txt` é ponto de conflito. Para
ligar o modelo (e cada script novo, do mesmo jeito), o integrador
adiciona uma linha em `data/scripts/CMakeLists.txt`:

```cmake
add_subdirectory(_template)
```

O `CMakeLists.txt` desta pasta já instala `script.py` e `README.md` em
`${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/_template`, no
mesmo padrão de `automask/`, `vosk/` e `whisper/`. Se a decisão for não
distribuir o modelo para o usuário final (só para quem desenvolve no
repositório), basta não adicionar a linha — o modelo continua
funcionando como referência no código-fonte.

## Checklist antes de considerar pronto

- [ ] `id` estável, igual ao nome da pasta, nunca reutilizado por outro
      script.
- [ ] Descrição diz o que faz, o que altera e o que não faz.
- [ ] Todo parâmetro com `label`, `description`, `default` e limites;
      nenhum número mágico escondido no algoritmo.
- [ ] `requires` declara modelos/ferramentas; `destructive` correto.
- [ ] Plano calculado antes de editar; `dry_run` não altera nada e
      devolve o plano.
- [ ] Toda edição dentro de `ctx.transaction(...)`: um Ctrl+Z desfaz
      a execução inteira; exceção/cancelamento faz rollback.
- [ ] Tempos em frames inteiros; conversão de ms/s feita uma vez, com
      o fps da sequência.
- [ ] Erros esperados viram mensagem clara em pt-BR (nada de
      `KeyError` cru); traceback vai para o painel, editor não cai.
- [ ] Retorno JSON-serializável resumindo examinado/planejado/aplicado.
- [ ] Testado: dry_run, aplicar, desfazer, cancelar no meio, rodar
      sem seleção e com parâmetro no limite mínimo/máximo.
