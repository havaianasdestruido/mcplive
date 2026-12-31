# mcplive applet framework (Phase 23)

Common Python library for mcplive applets. Zero third-party dependencies
(stdlib only, Python ≥ 3.10). An applet declares its parameters once and
gets: excellent `--help`, predictable output, documented exit codes,
parameter confirmation, an optional native file picker, an MCP stdio
client, and a direct-ffmpeg fallback for agents without MCP support.

## Writing an applet

```python
#!/usr/bin/env python3
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent))  # framework root

from mcplive_applet import (AppletSpec, Param, check_input_file,
                            check_output_file, main, run_ffmpeg)

def handler(ctx, args):            # return a dict = the result
    src = check_input_file(args.input)
    dst = check_output_file(args.output, overwrite=args.overwrite,
                            input_path=src)  # refuses output == input
    if ctx.mode == "mcp":          # delegate to the mcplive server
        return ctx.mcp.call_tool("my_tool", {"input": str(src), "output": str(dst)})
    if args.dry_run:
        return {"dry_run": True, "command": ["ffmpeg", "-i", str(src), str(dst)]}
    run_ffmpeg(["-i", str(src), "-y" if args.overwrite else "-n", str(dst)],
               ffmpeg=args.ffmpeg)
    return {"output": str(dst)}

main(AppletSpec(
    name="my-applet",
    description="One paragraph shown at the top of --help.",
    params=[
        Param("input", "Input media file", type="file-in", positional=True),
        Param("output", "Output media file", type="file-out",
              positional=True, required=True),
        Param("gain_db", "Gain in dB", type="number", default=0.0, min=-60, max=24),
    ],
    handler=handler,
    pickable_input="input",        # enables --pick-input
    examples=["my-applet in.mp4 out.mp4 --gain-db 3 --json"],
))
```

`Param` types: `string`, `integer`, `number`, `boolean` (flag), `file-in`,
`file-out`, `directory`, `time` (accepts `90`, `1:30`, `00:01:30.5`).
`choices=[...]` makes an enum; `min`/`max` bound numbers. Help text gains
format, range, default and "Required." automatically. Numeric parsing is
strict and finite: `nan`, `inf`, `1_0`, `1e999` and padded values are usage
errors, never silently accepted. Invalid specs (reserved/duplicate param
names, boolean positional, min > max, pickable input that is not a file-in
param, no backend) raise `ValueError` at declaration time.

## Contract (identical for every applet)

- **stdout** carries only the result; logs/errors go to **stderr**.
- `--json` prints exactly one object and never prompts:
  `{"ok", "applet", "version", "mode", "result", "error", "duration_ms"}`,
  where `error` is `{"code", "message", "exit_code", "hint"?}` or null.
  Usage errors honour `--json` too.
- **Confirmation**: on a terminal, parameters are summarized and the user
  confirms (prompt on stderr). `--yes`/`--json` skip it; non-TTY runs are
  never blocked. `--confirm` forces it (closed stdin → exit 6, never hangs).
- Flag abbreviations are not accepted (`--jso` ≠ `--json`): the spelling in
  `--help` is the only spelling. Filenames starting with `-` go after `--`.
  Every `--json` envelope — including usage, picker and validation errors —
  carries the real `version` and resolved `mode`. Handler results are made
  strictly JSON-safe (nested `Path`/tuple/set/bytes converted; non-finite
  floats are a `bad_result` error, never `NaN` in the envelope). A closed
  stdout exits 141 (SIGPIPE convention) without a traceback.
- **Exit codes** (also in every `--help`): 0 ok · 1 applet error ·
  2 usage · 3 input problem (missing/invalid/output exists/out of range) ·
  4 backend unavailable (ffmpeg, MCP server, picker) · 5 backend failed
  (ffmpeg ≠ 0, MCP tool/RPC error) · 6 not confirmed · 7 timeout ·
  130 Ctrl-C.
- Common flags: `--mode {auto,mcp,ffmpeg}`, `--mcp-command`,
  `--mcp-timeout`, `--ffmpeg`, `--ffprobe`, `--overwrite`, `--pick-input`,
  `--yes/-y`, `--confirm`, `--dry-run`, `--json`, `--quiet/-q`, `--version`.

## Backends

- `--mode ffmpeg`: direct ffmpeg/ffprobe argv calls (never a shell).
  This is the path for a weak agent with no MCP support: plain arguments
  in, JSON out. It is the default when no MCP command is configured.
- `--mode mcp`: `McpStdioClient` spawns `--mcp-command`
  (or `$MCPLIVE_MCP_COMMAND`, e.g. `mcplive --mcp-stdio`), speaks
  newline JSON-RPC: `initialize` (protocol 2025-11-25) →
  `notifications/initialized` → `tools/list` / `tools/call` / `ping`.
  `call_tool` returns `structuredContent` (falling back to parsed text)
  and raises exit 5 on `isError`. Notifications interleaved with
  responses are skipped (capped at 100 kept); server stderr is drained
  and its tail attached to errors. Each request has one overall deadline
  (`--mcp-timeout`, must be > 0): flooding notifications or non-JSON noise
  cannot extend it → exit 7. Malformed responses (non-object result,
  string `error`, non-list `content`) are exit 5 protocol errors, and
  shutdown is bounded even if the server ignores stdin EOF.
- `--mode auto` (default): MCP if a command is configured, else ffmpeg.
  Same applet arguments either way.

## Native file picker (`--pick-input`)

zenity → kdialog → tkinter (Linux), osascript (macOS), PowerShell
WinForms (Windows). `MCPLIVE_PICKER=none` disables it (headless/CI);
`MCPLIVE_PICKER=zenity|kdialog|osascript|powershell|tkinter` forces a
backend. No display / no backend → exit 4 with a hint to pass the path;
user cancels → exit 6. `applet --pick-input out.mp4` works: the lone
positional is understood as the output.

## Example + tests

- `examples/trim_clip.py` — real trim applet (stream copy or `--reencode`,
  `--start/--duration/--end`, MCP delegation via `--mcp-tool`).
- `tests/` — the original 13 unittest cases (help, JSON envelope, exit
  codes 2/3/4/5/6, confirmation accept/decline, dry-run, picker
  unavailable, MCP against `tests/fake_mcp_server.py`, auto-mode
  selection) plus `tests/test_stability.py` (strict parsing, spec
  validation, confirmation matrix, malformed/flooding MCP mocks, ffmpeg
  path guards, broken pipe) and `tests/fuzz_stability.py`, a seeded
  argument fuzzer asserting the envelope contract. Needs ffmpeg.

```sh
python3 examples/trim_clip.py --help
python3 -m unittest discover -s tests -v
python3 tests/fuzz_stability.py --cases 900 --seed 20261230
```
