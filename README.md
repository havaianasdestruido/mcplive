# mcplive — Kdenlive with a native MCP server

**mcplive** is a fork of [Kdenlive](https://kdenlive.org) that embeds a
[Model Context Protocol](https://modelcontextprotocol.io) (MCP) server
directly in the editor, so an AI agent (Claude Code, Codex, Cursor, …) can
open, inspect, edit, preview, QC and render real Kdenlive projects through
typed tools — with the same undo stack, the same project file format, and
the human always able to take over.

This is not a bridge script poking at MLT XML from outside: the server lives
in `src/mcp/`, runs on the GUI thread, and every mutation is a single named
undo step shared with the GUI (Ctrl+Z undoes what the agent did).

## What the agent gets

- **Dual-era protocol**: modern MCP `2026-07-28` (stateless,
  `server/discover`, MRTR elicitation, `subscriptions/listen`, Tasks
  extension) and legacy `2025-11-25` (also accepts `2025-06-18` /
  `2025-03-26`), negotiated per connection.
- **35 compound tools** (hundreds of actions): project/bin/timeline read+edit, effects,
  transitions, keyframes, titles, subtitles, audio, relink/proxy,
  perception (`preview_frame` returns a real image, contact sheet,
  waveform, QC report), workflows (rough cut, remove silences), prompts,
  async render with progress + ffprobe validation, jobs, OTIO
  import/export, and transcription.
- **Stable IDs** (`clip:…`, `track:…`, `bin:…`) persisted in the project,
  integer frames at a rational fps, `dry_run`, `expected_revision`,
  transactional rollback, and errors that teach the fix.
- **Safety by default**: MCP in the GUI is **off** until you turn it on;
  permission modes `read-only` / `edit` / `full`; read/write allowed-roots
  (`MCPLIVE_MCP_ROOTS`); destructive actions need confirmation
  (elicitation or a single-use `confirm_token`); full audit log. HTTP is
  loopback-only with a bearer token (`MCPLIVE_MCP_TOKEN`) and Origin/Host
  validation. No arbitrary-command escape hatch.

## Modes

```sh
kdenlive --mcp [project.kdenlive]   # headless server over stdio
kdenlive --mcp-http=8765            # headless + Streamable HTTP on 127.0.0.1
kdenlive --mcp-bridge               # stdio bridge to the running GUI
                                    # (enable MCP in Settings first)
```

Point any MCP client at one of those commands. Five-minute walkthrough:
[`dev-docs/mcp/quickstart.md`](dev-docs/mcp/quickstart.md).

## Building

Same dependencies as upstream Kdenlive (Qt ≥ 6.10, KDE Frameworks ≥ 6.21,
MLT ≥ 7.42, FFmpeg, OpenTimelineIO), plus the MCP server is on by default:

```sh
cmake -B build -G Ninja -DBUILD_MCP=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Details, exact versions and where distro packages fall short:
[`dev-docs/mcp/build.md`](dev-docs/mcp/build.md).

## Status

Built in phases (see [`PLAN.md`](PLAN.md)): 0 foundation, 1 protocol+read,
2 core editing, 3 live GUI, 4 effects/titles/subtitles/audio, 5
perception/workflows/prompts, 6 render/jobs/Tasks/OTIO/transcription,
7 hardening. Anything implemented in this fork *outside* MCP (new
transitions/effects) is registered in [`additions.md`](additions.md),
including whether projects using it still open in upstream Kdenlive.

The binary is still called `kdenlive` and project files stay compatible
with upstream. Everything below this section is the upstream Kdenlive
README.

---
![](data/pics/kdenlive-logo.png)

# Kdenlive

Kdenlive is a powerful, free and open-source video editor that brings professional-grade video editing capabilities to everyone. Whether you're creating a simple family video or working on a complex project, Kdenlive provides the tools you need to bring your vision to life.

For more information about Kdenlive's features, tutorials, and community, please visit our [official website](https://kdenlive.org).

There you can also find downloads for both stable releases and experimental daily builds for Kdenlive.

## Contributing to Kdenlive

Kdenlive is a community-driven project, and we welcome contributions from everyone! There are many ways to contribute beyond coding:

- Help translate Kdenlive into your language
- Report and triage bugs
- Write documentation
- Create tutorials
- Help other users on forums and bug trackers

Visit [kdenlive.org](https://kdenlive.org) to learn more about non-code contributions.

## Developer Information

### Technology Stack

Kdenlive is written in C++ and is using these technologies and frameworks:

- **Core Framework**: MLT for video editing functionality
- **GUI Framework**: Qt and KDE Frameworks 6
- **Additional Libraries**: frei0r (video effects), LADSPA (audio effects)

### Getting Started

1. Check out our [build instructions](dev-docs/build.md) to set up your development environment
2. Familiarize yourself with the [architecture](dev-docs/architecture.md) and [coding guidelines](dev-docs/coding.md)
4. If the MLT library is new to you check out [MLT Introduction](dev-docs/mlt-intro.md)
3. Join our Matrix channel `#kdenlive-dev:kde.org` for developer discussions and support

### Contributing Code

Kdenlive's primary development happens on [KDE Invent](https://invent.kde.org/multimedia/kdenlive). While we maintain a GitHub mirror, all code contributions should be submitted through KDE's GitLab instance. For more information about KDE's development infrastructure, visit the [KDE GitLab documentation](https://community.kde.org/Infrastructure/GitLab).

### Finding Things to Work On

- Browse open issues on [KDE Invent](https://invent.kde.org/multimedia/kdenlive/-/issues), for example those labeled with [First Task](https://invent.kde.org/multimedia/kdenlive/-/issues?label_name%5B%5D=First%20Task)
- Check the [KDE Bug Tracker](https://bugs.kde.org) for reported issues
- Look for issues tagged with "good first issue" or "help wanted"

Need help getting started? Join our Matrix channel `#kdenlive-dev:kde.org` - our community is friendly and always ready to help new contributors!

Please get in touch with us before working on a task, either by commenting in the issue or through our Matrix channel.
