# REPORT — Fase 23, applets tipo B1 (legenda + cortes por cena → .kdenlive)

Data: 30/12/2026. Pasta: `~/workspace/mcplive-phase23/type-b1/`. Sem push,
sem commit (só arquivos na pasta pedida).

## O que foi criado

| arquivo | o quê |
|---|---|
| `type_b1.py` | CLI única (stdlib): `check`, `legenda`, `cortes`, `validar`; `--help` com exemplos, `--json` em tudo, códigos de saída fixos |
| `README.md` | uso copiar-e-colar, pensado para agente fraco |
| `tests/test_type_b1.py` | 9 testes unittest (mídia sintética via ffmpeg) — **9/9 OK** |
| `examples/` | `demo.mp4` (3 cenas, 6s), `demo.srt`, `demo-legenda.kdenlive` (+`.kdenlive.ass`, `demo-legenda.srt`), `demo-cortes.kdenlive` — gerados e validados |

## Backend de transcrição — estado honesto

**Nesta máquina não há NENHUM backend de transcrição instalado.**
Verificado de verdade (`type_b1.py check --json`, 30/12/2026):

- `openai-whisper`: módulo `whisper` ausente
- `faster-whisper`: módulo `faster_whisper` ausente
- `whisper.cpp`: binário `whisper-cli`/`whisper-cpp` ausente no PATH
- `vosk`: módulo `vosk` ausente
- `ffmpeg`/`ffprobe`: presentes (`/usr/bin/`) — usados para sondar mídia,
  detectar cenas e (se um dia houver backend) extrair WAV 16 kHz
- `melt`/`kdenlive`: binários ausentes nesta VM

Consequências, sem maquiagem:

1. **A transcrição automática em si NÃO foi executada nem testada aqui.**
   O código dos 4 backends existe (import tardio, mesma ordem/honestidade
   do applet da Fase 18 `data/scripts/auto-captions`), mas nenhum caminho
   rodou de ponta a ponta. Quem instalar um backend precisa rodar uma vez
   e conferir; o risco maior é API de versão (ex.: assinatura do
   `faster-whisper`) e o formato de saída do `whisper-cli`.
2. **O caminho testado de verdade é `--srt` de entrada** (SRT/VTT →
   projeto com legenda nativa editável). É também o fallback que a tarefa
   previa ("transcrição via backend disponível **ou SRT de entrada**").
3. Sem backend e sem `--srt`: saída JSON `status:"blocked"`, **exit 3**,
   nenhum projeto criado, nenhuma legenda inventada (testado:
   `test_legenda_no_backend_no_srt_is_blocked_not_invented`).

Para destravar a transcrição automática (escolha do Pato, nada instalado
por conta própria): `pip install faster-whisper` (leve, CPU) ou
`pip install openai-whisper` (puxa torch, pesado), ou whisper.cpp +
modelo ggml. O primeiro uso baixa o modelo (`--model base` padrão).

## Como a legenda fica editável (formato real, conferido no código)

Não é título queimado nem clipe de texto: é a faixa de legenda nativa.
Conferido em `src/bin/model/subtitlemodel.cpp` e `src/doc/kdenlivedoc.cpp`
do repo da Fase 22:

- arquivo ` <projeto>.kdenlive.ass` ao lado do projeto (convenção de
  `KdenliveDoc::subTitlePath`: nome do projeto + `.ass`), no formato que
  `SubtitleModel::saveSubtitleData` escreve (`[Script Info]`,
  `[Kdenlive Extradata]`, `[V4+ Styles]`, `[Events]` com `Dialogue:`);
- propriedade `kdenlive:sequenceproperties.subtitlesList` na sequência:
  `[{"id":0,"name":"Subtitles","file":"<caminho .ass>"}]`;
- filtro `avfilter.subtitles` na sequência com `av.filename` → o `.ass`,
  `av.alpha=1`, `internal_added=237` (como o `SubtitleModel` monta).

Editar a legenda na GUI regrava o `.ass`. Ao lado vai um `.srt` de revisão
(cópia; editar ele não muda o projeto — dito no README e no JSON).
O `.ass` gerado também renderiza via libass do ffmpeg (testado:
`ffmpeg -vf subtitles=demo-legenda.kdenlive.ass`).

## Cortes por cena

- Detecção real com ffmpeg `select='gt(scene,TH)',showinfo`
  (`--threshold` padrão 0.4), `--min-scene` funde cena curta demais,
  `--cuts 2.5,5.0` manual dispensa detecção.
- Projeto com um `entry` por cena em V1 e A1 (mesmo `chain0`, in/out por
  cena, sem buracos), guias "Cena N" nos cortes.
- Limitação real encontrada no teste: a métrica `scene` do ffmpeg é
  baseada em luma — troca de cor sólida **vermelho→verde não foi
  detectada** nem com threshold baixo (score ~0); preto→branco→azul
  detectou exato (2.0s, 4.0s). Cena parecida pode escapar: baixar
  `--threshold` ou usar `--cuts`. Sem corte detectado, gera projeto de
  um clipe só com `warnings` no JSON (não finge corte).

## Estrutura do .kdenlive e validação

Estrutura espelhada de projeto real (`mcplive-phase8/mcplive-minimal.kdenlive`):
`<mlt producer="main_bin">`, profile sondado da mídia (ffprobe: tamanho,
fps racional, duração), producer preto, `chain0` (timeline,
`avformat-novalidate`) + `chain1` (bin, `avformat`), tractores A1/V1 com
2 playlists cada, sequência com transitions `qtblend`/`mix`
(`internal_added=237`), `main_bin` com docproperties, `tractor4` de
projeto. `out` inclusivo (último frame), tempos `HH:MM:SS.mmm`,
`kdenlive:clip_type` pelo enum real (AV=3, Video=2, Audio=1), hash/tamanho
do arquivo de mídia preenchidos, `resource` relativo à pasta do projeto.

Validador (`validar` + automático após gerar): XML bem-formado, raiz
`<mlt producer="main_bin">`, profile válido, ids únicos, `main_bin`,
sequência, tractor de projeto, toda referência a producer existe,
`in <= out` em tudo, mídia citada existe (aviso), `subtitlesList` é JSON
válido, `.ass` existe/parseia/tem diálogos com `end > start`, filtro de
legenda presente e apontando para o mesmo arquivo. Exit 5 se inválido.

**Não provado:** abrir os projetos gerados no Kdenlive/mcplive de verdade
(sem binário nesta VM) nem renderizar via melt. A estrutura segue o
projeto real da Fase 8 e o código-fonte de legendas, mas o aceite final é
abrir `examples/demo-legenda.kdenlive` e `demo-cortes.kdenlive` no editor.
Se o editor reclamar de algo (ex.: docproperty faltante), é ajuste pontual
no `build_project`, não redesenho.

## Verificação executada

- `python3 -m unittest discover -s tests -v` → 9/9 OK (parse SRT,
  fusão de cena curta, shape do check, validador com XML torto/ausente,
  legenda via SRT, bloqueio sem backend, detecção de 3 cenas cobrindo a
  duração sem buraco, cortes manuais, `--help`/`check --json`).
- Exemplos gerados pela CLI e revalidados: `demo-legenda` (3 legendas,
  válido, 0 erros/0 avisos) e `demo-cortes` (cortes em 2.0/4.0, 3 cenas,
  válido).
- `legenda` sem backend/`--srt` → exit 3, JSON `blocked`, nenhum arquivo.
