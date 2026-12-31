# Fase 23 — frente framework CLI dos applets

Biblioteca comum Python em `~/workspace/mcplive-phase23/framework/`,
zero dependências (stdlib, Python ≥ 3.10). Sem commit/push, sem tocar
no repo compartilhado.

## Arquivos

- `mcplive_applet/cli.py` — núcleo: `AppletSpec`/`Param` declarativos →
  argparse com `--help` completo (parâmetros com formato/faixa/default,
  exemplos, contrato de saída, tabela de exit codes), flags comuns,
  confirmação de parâmetros, envelope JSON, resolução de modo.
- `mcplive_applet/errors.py` — `ExitCode` + `AppletError` (code estável,
  mensagem, exit code, hint acionável).
- `mcplive_applet/mcp_client.py` — cliente MCP stdio simples.
- `mcplive_applet/ffmpeg_direct.py` — backend sem MCP (ffmpeg/ffprobe).
- `mcplive_applet/picker.py` — seletor de arquivo nativo opcional.
- `mcplive_applet/__init__.py` — API pública.
- `examples/trim_clip.py` — applet exemplo funcional (trim real).
- `tests/test_framework.py` + `tests/fake_mcp_server.py` — 13 testes.
- `README.md` — como escrever um applet + contrato.

## O que cada requisito virou

- **argparse com --help excelente / parâmetros claros**: applet declara
  `Param`s tipados (`string/integer/number/boolean/file-in/file-out/
  directory/time` — time aceita `90`, `1:30`, `00:01:30.5`; `choices`
  vira enum; `min/max` viram faixa no help e validação com erro que
  ensina). Help sempre traz exemplos, contrato de saída e exit codes.
- **Saída previsível**: stdout só com o resultado; logs/erros em stderr.
  `--json` = exatamente um objeto
  `{ok, applet, version, mode, result, error{code,message,exit_code,hint?}, duration_ms}`,
  inclusive em erro de uso. Exit codes documentados: 0 ok, 1 erro do
  applet, 2 uso, 3 entrada (não existe/inválida/saída existe/fora da
  faixa), 4 backend indisponível, 5 backend falhou, 6 não confirmado,
  7 timeout, 130 Ctrl-C.
- **Seletor nativo opcional**: `--pick-input` (zenity→kdialog→tkinter;
  osascript no macOS; PowerShell WinForms no Windows).
  `MCPLIVE_PICKER=none` desliga; sem display/backend → exit 4 com hint;
  cancelou → exit 6. `applet --pick-input out.mp4` entende o posicional
  único como saída.
- **Confirmação de parâmetros**: em terminal, resume os parâmetros e
  pergunta (prompt em stderr, não polui stdout). `--yes`/`--json`
  pulam; fora de TTY nunca bloqueia agente/script; `--confirm` força
  (stdin fechado → exit 6, nunca trava nem assume "sim").
- **Cliente MCP stdio**: spawn de `--mcp-command`/`$MCPLIVE_MCP_COMMAND`
  (shlex, nunca shell), JSON-RPC por linha, `initialize` protocolo
  2025-11-25 (o mesmo do servidor mcplive, conferido nos golden da
  Fase 18) → `notifications/initialized` → `tools/list`/`tools/call`/
  `ping`; `call_tool` devolve `structuredContent` (fallback: texto
  parseado), `isError` → exit 5; notificações intercaladas são
  ignoradas; stderr do servidor é drenado em thread (sem deadlock) e a
  cauda entra no erro; timeout por request → exit 7.
- **Modo sem MCP (agente fraco)**: `--mode ffmpeg` roda ffmpeg direto;
  `--mode auto` (default) usa MCP só se houver comando configurado,
  senão ffmpeg — mesmos argumentos nos dois modos. Erro de MCP
  indisponível traz hint apontando o modo ffmpeg.

## Testes (executados)

`python3 -m unittest discover -s tests -v` → **13/13 OK** (~13s,
ffmpeg real): help completo; trim ffmpeg com envelope JSON e duração
conferida via ffprobe; exit 3 entrada inexistente e saída existente;
exit 2 flag inválida (JSON); confirmação recusada exit 6 sem criar
arquivo e aceita exit 0; `--dry-run` não cria nada; picker
indisponível exit 4; modo MCP contra servidor fake (initialize,
notificação intercalada, structuredContent, eco de argumentos);
`isError` exit 5; binário MCP inexistente exit 4 com hint ffmpeg;
`auto` prefere MCP com comando configurado.

Demo manual: `trim_clip.py in.mp4 out.mp4 --start 1 --duration 1 --json`
→ `ok:true, mode:"ffmpeg", duration_seconds:1.3` (stream copy alinha em
keyframe; a duração reportada é a real, medida — `--reencode` é
frame-accurate), exit 0; entrada inexistente → envelope de erro exit 3.

## Limites honestos

- Cliente MCP testado contra servidor fake que imita o contrato dos
  golden da Fase 18, **não** contra o binário mcplive real (não há
  binário construído nesta frente). Nome da tool do exemplo
  (`trim_clip`, via `--mcp-tool`) é parâmetro: precisa existir no
  `tools/list` do servidor real.
- Picker não testado com diálogo real (ambiente headless): caminhos de
  indisponível/cancelamento testados; zenity/kdialog/osascript/
  PowerShell/tkinter são invocações padrão, sem teste visual.
- Sem empacotamento (pyproject/wheel) — applets importam via path do
  framework; empacotar é decisão da integração.
