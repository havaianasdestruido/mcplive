# mcplive applets — framework + cortar silêncio (Fase 22, frente a)

Applets determinísticos (sem IA) que falam MCP com o mcplive/Kdenlive,
com assistente de **um parâmetro por vez no topo da tela** e **tela de
confirmação final** (resumo + plano calculado) antes de executar qualquer
coisa. Só stdlib Python 3 + ffmpeg/ffprobe para o applet de silêncio.

## Uso

```bash
cd ~/workspace/mcplive-phase22/a-framework
python3 -m mcplive_applets list
python3 -m mcplive_applets run cortar-silencio            # GUI tkinter
python3 -m mcplive_applets run cortar-silencio --cli      # mesmo assistente no terminal
python3 -m mcplive_applets run cortar-silencio --cli --yes \
    --set arquivo=video.mp4 --set preset=agressivo --set acao=exportar
python3 -m mcplive_applets run cortar-silencio \
    --mcp-cmd 'kdenlive --mcp'   # ou MCPLIVE_MCP_CMD; ação "mcp" no assistente
```

## Seletor de arquivo nativo

| Plataforma | Como |
|---|---|
| Windows | `tkinter.filedialog` → diálogo comum do Win32 |
| macOS | `tkinter.filedialog` → painel nativo |
| Linux | `kdialog` (Qt/KDE) ou `zenity` (GTK/GNOME) conforme `XDG_CURRENT_DESKTOP`; sem eles, diálogo do Tk |

## Applet cortar-silêncio

Parâmetros, um por vez: arquivo → preset (suave/padrão/agressivo/
personalizado) → limiar (dB) → tolerância (duração mínima do silêncio, s)
→ respiro em ms fixos ou % do silêncio → valor do respiro → FPS →
ação → arquivo de saída.

Ações ao confirmar:

- **plano**: grava `<arquivo>.plano-silencio.json` (silêncios, cortes,
  trechos mantidos, total removido e o equivalente MCP). Não mexe em nada.
- **exportar**: gera `<arquivo>.sem-silencio.wav` via ffmpeg (atrim+concat).
- **mcp**: chama `edit_workflow` com `action: remove_silences`,
  `silence_ranges` em frames já com respiro embutido e `padding_frames: 0`
  (contrato do script cut-silences da Fase 18), no clip selecionado no editor.

Detecção é por amplitude (`ffmpeg silencedetect`), sem VAD/IA: sussurro e
música baixa contam como fala se estiverem acima do limiar.

## Criar outro applet

Um módulo novo com `make_applet() -> Applet` (params ordenados,
`build_plan` sem efeito colateral, `execute` pós-confirmação) e uma linha
em `registry()` no `__init__.py`. GUI, CLI, validação, voltar/cancelar e
confirmação vêm do framework.

## Testes

```bash
python3 -m unittest discover -s tests -v          # GUI pula sem display
xvfb-run -a python3 -m unittest discover -s tests -v   # inclui a GUI
```

16 testes: máquina de estados, validação, seletor por plataforma, cliente
MCP contra servidor falso stdio, cortes em ms/%, plano/exportação/MCP com
áudio sintético (tom+silêncio gerado por ffmpeg), CLI de ponta a ponta e
GUI passo a passo sob Xvfb.
