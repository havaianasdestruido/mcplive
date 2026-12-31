# mcplive Fase 23 — applets tipo B2 (geradores de projeto)

Geradores de projeto `.kdenlive` **editável** (não renderizam nada): o agente
gera, o humano abre no Kdenlive/mcplive e continua editando.

Arquivo único: `mcplive_b2.py` — só stdlib Python 3.10+ e `ffprobe`/`ffmpeg`
no PATH. Sem pip, sem rede.

## Comandos

```bash
# 1) Multicam: 2+ ângulos, sync por áudio (correlação) ou offset manual
./mcplive_b2.py multicam --angle cam1.mp4 --angle cam2.mp4 --sync audio \
    --cuts 0:1,10:2,25:1 -o multi.kdenlive --json
./mcplive_b2.py multicam --angle a.mp4 --angle b.mp4 --offsets 0,-2.5 -o multi.kdenlive

# 2) Template intro/outro aplicado a um vídeo (intro/outro: vídeo ou imagem)
./mcplive_b2.py intro-outro --intro intro.mp4 --video main.mp4 \
    --outro outro.png --outro-duration 3 --fade 0.5 --title "Meu canal" \
    -o final.kdenlive --json

# 3) Lote de shorts verticais 9:16 — um projeto por short + manifest.json
./mcplive_b2.py shorts --input live.mp4 --segments 0-30,45-75,1:30-2:00 \
    --out-dir shorts/ --json
./mcplive_b2.py shorts --input live.mp4 --every 30 --count 5 --out-dir shorts/

# 4) Validar qualquer .kdenlive (XML, ids, referências, recursos)
./mcplive_b2.py validate multi.kdenlive --strict-files --json
```

`--help` em tudo (`./mcplive_b2.py multicam --help`). `--json` em todos os
subcomandos: sucesso e erro saem como JSON em stdout (`{"ok": true/false, ...}`),
exit code 0/2 — feito para agente fraco não precisar parsear texto.

## Semântica que importa

- **Multicam**: um ângulo por track de vídeo (V1 = 1º `--angle`). `--sync audio`
  correlaciona o envelope de energia (janelas de 10 ms, FFT stdlib) de cada
  ângulo contra o 1º e reporta `lag_seconds`/`shift_seconds`/`confidence`.
  Shift positivo empurra o ângulo para a direita (blank no início); negativo
  corta o início do clipe. `--offsets` manual vence o sync. `--cuts tempo:ângulo`
  gera uma track de **programa** no topo com os trechos escolhidos (as tracks
  de ângulo ficam embaixo, intactas). Áudio: só o de `--audio-angle` (padrão 1)
  ou `--audio all`.
- **Intro/outro**: intro + principal + outro em sequência numa track; imagem
  usa `--intro-duration`/`--outro-duration`. `--trim-start/--trim-end` cortam o
  principal, `--fade` põe fade in/out (brightness+volume), `--title` texto
  sobreposto via `dynamictext` do MLT (**experimental**, ver REPORT.md).
- **Shorts**: perfil 1080x1920, `--mode crop` (preenche cortando lados via
  `qtblend rect`, `--focus-x 0..1` escolhe o enquadramento) ou `fit`
  (letterbox). Um `.kdenlive` por short + `manifest.json`.
- Recursos são referenciados por **caminho relativo** ao projeto quando
  possível; UUIDs determinísticos (rerodar gera o mesmo projeto).

## Testes e exemplos

```bash
python3 -m unittest discover -s tests -v   # 6 testes, mídia sintética via ffmpeg
```

`examples/` tem mídia sintética pequena + os 3 projetos gerados e validados
(`multicam.kdenlive` com sync detectando lag de 2,0 s, `intro-outro.kdenlive`,
`shorts/short-01|02.kdenlive` + manifest).
