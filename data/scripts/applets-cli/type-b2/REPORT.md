# REPORT — Fase 23 mcplive, frente applets tipo B2

Data: 2026-12-30. Sem push (nada foi commitado/pushado; só arquivos novos em
`~/workspace/mcplive-phase23/type-b2/`).

## Entregue

Um arquivo único `mcplive_b2.py` (executável, só stdlib + `ffprobe`/`ffmpeg`
no PATH) com 4 subcomandos, `--help` completo e `--json` em todos (sucesso e
erro em JSON no stdout, exit 0/2):

1. **`multicam`** — 2+ ângulos (`--angle` repetido), um por track de vídeo.
   - `--sync audio`: sincroniza cada ângulo contra o 1º correlacionando o
     envelope de energia do áudio (RMS em janelas de 10 ms, correlação via
     FFT implementada em stdlib, sem numpy). Reporta `lag_seconds`,
     `shift_seconds` e `confidence` (0–1) por ângulo.
   - `--offsets 0,-2.5,1`: offset manual (vence o sync). Shift positivo =
     blank no início da track; negativo = corta o início do clipe.
   - `--cuts 0:1,10:2,25:1`: gera track de programa no topo com os trechos
     escolhidos; tracks de ângulo ficam intactas embaixo.
   - `--audio-angle N` (padrão 1) ou `--audio all`.
2. **`intro-outro`** — template intro/outro aplicado a um vídeo: intro +
   principal + outro em sequência, editável. Intro/outro aceitam vídeo ou
   imagem (`--intro-duration`/`--outro-duration`), `--trim-start/--trim-end`,
   `--fade` (brightness+volume no principal), `--title` (dynamictext).
3. **`shorts`** — lote vertical 9:16 (1080x1920 padrão), **um projeto
   `.kdenlive` por short** + `manifest.json`. Trechos via
   `--segments 0-30,45-75` (aceita `mm:ss`) ou `--every 30 --count N`.
   `--mode crop` (preenche via `qtblend rect`, `--focus-x 0..1`) ou `fit`
   (letterbox). `--title` com `{n}` = número do short.
4. **`validate`** — valida XML bem-formado, ids únicos, referências de
   produtor existentes, `main_bin`, tractor de sequência e existência dos
   recursos (`--strict-files` transforma recurso faltando em erro).

Estrutura do XML espelhada dos projetos reais da Fase 8
(`~/workspace/mcplive-phase8/mcplive-minimal.kdenlive`, Kdenlive 27.03.70 /
MLT 7.42.0): profile, producer black, chains `avformat-novalidate`/`qimage`,
playlist + playlist vazia por track dentro de tractor, sequência com
transições internas `qtblend` (vídeo) e `mix` (áudio), `main_bin` com
docproperties e cópias dos clipes, `projectTractor`. Recursos por caminho
relativo ao projeto; UUIDs determinísticos (uuid5).

## Validação feita

- `python3 -m unittest discover -s tests -v` → **6/6 OK** (mídia sintética
  gerada com ffmpeg nos próprios testes):
  - lag de áudio detectado: evento a 2 s na cam A e 4 s na cam B →
    `lag=2.0 s`, `shift=-2.0 s`, confiança 0,988 no exemplo;
  - multicam com sync + cortes: 3 tracks de vídeo, 3 cortes, validate ok;
  - offset manual gera `<blank length="00:00:01.500"/>`;
  - intro/outro (vídeo+imagem) soma 10,0 s na ordem intro/main/outro;
  - shorts: perfil 1080x1920 conferido no XML, manifest criado;
  - erro com `--json` sai `{"ok": false, ...}` e exit 2.
- Exemplos gerados e validados com `--strict-files` (0 erros, 0 avisos):
  `examples/multicam.kdenlive`, `examples/intro-outro.kdenlive`,
  `examples/shorts/short-01.kdenlive`, `examples/shorts/short-02.kdenlive`
  (+ mídia sintética em `examples/media/`, ~76 KB no total).
- Bug achado e corrigido no caminho: `--max-lag` (120 s) maior que a duração
  fazia o índice da correlação dar wrap (`k % n`) e achar pico fantasma;
  agora o lag é limitado ao comprimento dos envelopes.

## Limites honestos / não provado

- **Não abri os projetos na GUI do Kdenlive/mcplive nem renderizei com melt**
  (nenhum dos dois está instalado nesta VM — `which melt kdenlive` vazio).
  A prova é: XML bem-formado + estrutura idêntica à dos projetos da Fase 8
  que o fork gerou/abriu + validador estrutural próprio. Aceite visual na
  GUI continua pendente, como nas fases anteriores.
- `--title` (filtro `dynamictext`) e `--fade` (`brightness`/`volume` com
  keyframes `tempo~=valor`) seguem a sintaxe MLT conhecida e o padrão de
  filtro-no-entry observado nos projetos da Fase 8, mas não foram
  renderizados; tratar como experimentais até abrir na GUI.
- Sync por áudio: resolução de 10 ms (envelope), usa no máximo os primeiros
  600 s de áudio, lag máximo padrão 120 s (`--max-lag`). Áudio muito
  diferente entre câmeras (ex.: uma só com voz, outra só com música) pode
  dar confiança baixa — o JSON reporta a confiança para o agente decidir
  cair para `--offsets` manual.
- Multicam é "simples" de propósito: sem agrupamento de clipes, sem
  monitor multicam nativo do Kdenlive; a edição é pelas tracks + track de
  programa opcional.
- Shorts: crop é retângulo fixo (sem tracking de rosto/assunto); sem
  legendas automáticas; sem fundo borrado (só crop/fit).

## Arquivos

- `mcplive_b2.py` — geradores + validador (arquivo único)
- `README.md` — uso rápido com exemplos copiáveis
- `tests/test_b2.py` — 6 testes (unittest, mídia sintética)
- `examples/` — mídia sintética + 4 projetos gerados/validados + manifest
- `REPORT.md` — este arquivo
