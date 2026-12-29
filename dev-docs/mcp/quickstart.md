<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# mcplive quickstart — agent editing in 5 minutes

Goal: an MCP client (Claude Code, Codex, Cursor, VS Code, …) creates a
project, imports two clips, cuts them together, previews a frame, renders
and validates the output — without you touching the timeline.

## 1. Build (once)

You need Qt ≥ 6.10, KDE Frameworks ≥ 6.21, MLT ≥ 7.42, FFmpeg and
OpenTimelineIO. If your distro is older, read [`build.md`](build.md) first —
it says exactly where packages fall short.

```sh
cmake -B build -G Ninja -DBUILD_MCP=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --install build --prefix "$HOME/.local"   # or run from build/bin
```

Check the server starts (Ctrl+C to stop; it speaks JSON-RPC on stdio, so a
silent terminal is correct):

```sh
kdenlive --mcp </dev/null; echo "exit=$?"
```

## 2. Pick a mode

| Mode | Command | When |
|---|---|---|
| Headless | `kdenlive --mcp [project.kdenlive]` | Batch/agent-only work, CI, scripts |
| Live GUI | enable MCP in Settings, client runs `kdenlive --mcp-bridge` | You watch the timeline move; Ctrl+Z undoes the agent |
| HTTP | `MCPLIVE_MCP_TOKEN=secret kdenlive --mcp-http=8765` | Clients that only speak Streamable HTTP (loopback only) |

GUI mode is **off by default** — no listener exists until you enable it in
Settings → MCP and pick a permission mode (`read-only`, `edit`, `full`).
See [`gui.md`](gui.md).

## 3. Connect your client

Generic MCP client config (stdio server named `mcplive`):

```json
{
  "mcpServers": {
    "mcplive": {
      "command": "kdenlive",
      "args": ["--mcp"],
      "env": { "MCPLIVE_MCP_ROOTS": "/home/you/videos" }
    }
  }
}
```

`MCPLIVE_MCP_ROOTS` limits which folders the agent may read/write
(`MCPLIVE_MCP_READ_ROOTS` / `MCPLIVE_MCP_WRITE_ROOTS` to split them).
Per-client config locations and quirks: [`clients.md`](clients.md).

For the live GUI, swap `"args": ["--mcp"]` for `"args": ["--mcp-bridge"]`
and start Kdenlive normally first, with MCP enabled.

## 4. First edit (talk to the agent)

> Call `app_status`, create a new project, import `red.mp4` and `green.mp4`
> from my videos folder, rough-cut the first 5 frames of each back to back,
> show me a preview frame, then render to `out.mp4` and validate it.

What happens under the hood, and what to expect back:

1. `app_status` — confirms mode, permission level, protocol era.
2. `project {action:"new"}` → `bin_import {paths:[…]}` returns stable
   `bin:…` ids.
3. `edit_workflow {action:"rough_cut", segments:[…]}` — one undo step;
   add `"dry_run": true` to see the plan first.
4. `preview_frame {frame:2}` — returns a real PNG the agent can look at.
5. `render {action:"start", format:"mp4", output_path:"…"}` returns a
   `job:…` id immediately; poll `render {action:"status"}` — completion
   includes ffprobe validation, so "rendered" means verified.

Times are integer frames at the project fps. Destructive steps (overwrite,
delete) ask for confirmation — elicitation if your client supports it,
otherwise a single-use `confirm_token` you approve by repeating the call.

## 5. Where to go next

- Tool catalogue: [`tools-reference.md`](tools-reference.md)
- Safety model in full: [`security.md`](security.md)
- Render/jobs/OTIO/transcription: [`render.md`](render.md)
- Effects, perception, conformance: [`effects.md`](effects.md),
  [`perception.md`](perception.md), [`conformance.md`](conformance.md)
- Roadmap and design: [`../../PLAN.md`](../../PLAN.md); non-MCP fork
  additions: [`../../additions.md`](../../additions.md)
