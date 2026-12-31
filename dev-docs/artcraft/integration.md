# ArtCraft integration (Phases 25-28)

Catalog of 20 Craft apps (`src/artcraft/artcraftcatalog.h`, the single
source of truth for ids/names/CLIs/formats) and CLI discovery
($ART_CRAFT_CLI naming that app's CLI or a directory holding it,
~/.local/bin, /usr/local/bin, /opt/homebrew/bin, app bundle, PATH).

What is wired today: the MCP proxy tool `artcraft` in MCPLive's own MCP
(apps/tools/call, proxied names artcraft.<app>.<tool>) over a stdio
JSON-RPC client per app. MCP argv is per app, not uniform:
PhotoCraft/FigCraft/DesignCraft/WordCraft require
`mcp --automation-read-root <dir> --automation-write-root <dir>`
(existing dirs; a dedicated automation folder is created for them),
LightCraft/FilmCraft reject those flags and take plain `mcp`. The
unified gateway is `craft-ai-mcp --stdio` (Launcher, Settings -> AI
agents).

What is NOT wired yet: the launcher/round-trip headers
(`artcraftlauncher.h`, `artcraftroundtrip.h`) have no caller in the
bin/timeline UI or settings -- apps are not registered as external
apps like Glaxnimate/Inkscape yet, and nothing launches from the
editor. Round-trip routing by kind, when wired, is image->PhotoCraft,
svg->VectorCraft, video->EffectCraft, animation->AniCraft,
audio->SoundCraft, returning as a new version <name>.vN.<ext> in the
bin with .artcraft-history.json. No app is bundled.
# ArtCraft suite integration (Phases 29-30)
MCPLive sits in the ArtCraft suite as the MCP-native video editor.
- Formats: data/artcraft/formats.json maps 19 of the 20 catalog apps
  (Phase 25) to interchange extensions -- Craft Anything has none of
  its own and is the fallback app, so it is not listed.
  primary_extensions names the contested-extension owner
  (pdf->PdfCraft, mp4/mov->FilmCraft, md/txt->NoteCraft), matching the
  catalog; list order is not priority. Native suite project files stay
  opaque and open in their
  owning app, MCPLive exchanges rendered media (alpha WebM/ProRes),
  SVG titles, audio stems and OTIO timelines (tools/artcraft/).
- OTIO is the timeline bridge to FilmCraft/EffectCraft; the bridge
  manifest records media relink hints and known lossy parts.
- Shared templates: mcplive-template.json with placeholder slots per
  suite app (title art, hero still, music).
- Identity: original craft-style theme tokens/QSS, launcher entry,
  home page and icon. No proprietary ArtCraft assets are copied;
  suite names are used only to describe interoperability.
- Launch/edit round-trip and the suite MCP client belong to the
  neighbouring phases; this phase ships formats, templates, theme.
