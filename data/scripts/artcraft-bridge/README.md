# MCPLive x ArtCraft bridge (Phases 31-32)

Phase 31 - shared library in the bin: discovers the 20 catalog Craft
helper CLIs (same ids/order as the Phase 25 catalog; `<app>-cli mcp`,
with per-app argv: PhotoCraft/FigCraft/DesignCraft/WordCraft also get
`--automation-read-root/--automation-write-root` pointing at a
dedicated folder, LightCraft gets `--library $LIGHTCRAFT_LIBRARY` when
set), indexes LightCraft library photos plus shared
materials/fonts/LUTs, emits a bin manifest and imports media into the
MCPLive bin through its own MCP `bin_import` tool (`paths` +
`folder_id`, `folder:<id>` from `bin_list` or `folder:root`; the
manifest folder name is metadata, not a `bin_import` argument).

Phase 32 - cross-app automation: one workflow JSON orchestrates
MCPLive + any installed Craft app over their stdio MCP servers, with
`${var.x}` / `${step.id.field}` references and `--dry-run` plans.
Built-in recipes: `lightcraft-photos-to-bin` (caller supplies
`--var paths='[...]'`, e.g. from `assets --manifest`, and optionally
`--var folder_id=folder:<id>`; the LightCraft step only verifies the
server surface via `command_list`, paths are not read from LightCraft)
and `lut-grade-export` (caller supplies `clip_id` from `timeline_get`,
`catalog_id` + `effect_params` from `effects_catalog`, and `output`;
argument names mirror the real `effect_edit`/`render` schemas).
Applets/agentic mode call the same CLI; tool names in Craft apps are
verified at runtime (`command_list` is their source of truth).

    python3 -m mcplive_artcraft.cli apps
    python3 -m mcplive_artcraft.cli assets --manifest bin.json
    python3 -m mcplive_artcraft.cli import-to-bin --dry-run
    python3 -m mcplive_artcraft.cli run lut-grade-export --dry-run --var clip_id=clip:1 --var catalog_id=<id> --var effect_params='{}' --var output=out.mp4

Integration into the app tree: install this package under
`data/scripts/artcraft/` (add_subdirectory in data/scripts/CMakeLists.txt)
and document in additions.md. No ArtCraft code/assets included;
trademarks belong to their owners; unofficial integration.
