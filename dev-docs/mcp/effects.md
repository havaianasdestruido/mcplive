# MCP effects, transitions, keyframes, titles, subtitles, audio (Phase 4)

Phase 4 adds seven compound write tools. Every mutation goes through
the same transaction framework as Phase 2: one named undo step shared
with the GUI, `dry_run`, `expected_revision`, `confirm_token` (or
elicitation) for destructive actions, permission modes and audit.
Frames are always integers at project fps; ids are prefixed and
persistent where the entity has one (`effect:<uuid>`,
`composition:<uuid>` via `kdenlive:mcp_id`).

## Tools

| Tool | Actions | Notes |
|---|---|---|
| `effect_edit` | `add`, `update`, `remove`, `reorder`, `copy`, `preset_list`, `preset_apply`, `preset_save`, `set_transform`, `set_color` | Validated against the effects catalog (`effects_catalog` read tool). Returns `effect_id`. |
| `transition_edit` | `mix`, `crossfade`, `composition_add`, `composition_update`, `composition_remove` | Same-track mix/crossfade plus cross-track compositions; returns `composition_id`. |
| `keyframes` | `set`, `list`, `remove`, `move` | Per (effect or clip, parameter); interpolation `linear`/`smooth`/`hold`; values validated against the catalog range. |
| `title_edit` | `create`, `update` | Editable title clip in bin+timeline (never a baked image); templates `simple` and `lower_third`; text/font/size/color/position. |
| `subtitles` | `list`, `import`, `export`, `add`, `update`, `remove`, `style` | SRT and WebVTT; times in integer frames. `from_transcription` is a Phase 6 job and returns a clear error. |
| `audio_edit` | `volume`, `pan`, `fade_in`, `fade_out`, `mute`, `solo`, `loudness_measure`, `loudness_adjust`, `ducking`, `extract_audio` | Volume/pan in dB; loudness in LUFS (`dry_run` shows measured LUFS and the gain that would be applied); ducking is simplified keyframe-based gain from a voice track (see below). |
| `media_relink` | `relink`, `relink_all_missing` | One clip by path, or every missing clip searched in a folder; paths obey allowed-roots. |
| `media_proxy` | `enable`, `disable`, `status` | Proxy state per clip/project. |

Read actions inside write tools (`preset_list`, `keyframes list`,
`subtitles list`, `loudness_measure`, `media_proxy status`) do not
bump the revision and are allowed in `read-only` mode.

## Parameter validation teaches the range

An invalid parameter is refused before anything is applied, and the
error names the parameter, its type, its valid range and its default,
for example:

```
parameter 'level' of effect 'brightness' must be number in range
-1..1 (default 0), got 5
```

Discover effects and their parameters with `effects_catalog`
(`list` with `query`/`category`, then `get` by id) instead of guessing
ids. Unknown effect ids point back to the catalog; stale
`effect_id`/`composition_id` values say `stale_id` and tell the agent
to re-read the clip with `clip_get`.

## Loudness and ducking

`loudness_measure` reports integrated LUFS for a clip/track.
`loudness_adjust` with `target_lufs` applies the gain difference as
one undo step; with `dry_run: true` it reports measured LUFS, target
and `gain_db` without changing anything — always dry-run first when
the target matters.

Ducking is deliberately simplified: given a music clip/track and a
`voice_track_id`, it writes volume keyframes that lower the music
while voice clips are present. It is not sidechain compression; the
result is ordinary keyframes the user can inspect and undo.

## Verification without preview

Visual preview of the monitor is Phase 5. In Phase 4, verify with
`clip_get` / `timeline_get` (effects, keyframes, compositions and
subtitles are reflected there), then save and reopen: persistent ids
and parameters must survive the round-trip, and every step must undo
with one `history undo` (or Ctrl+Z in the GUI).

## Tests

Golden cases 37–44 in `tests/mcp/golden/` cover effect+keyframes+undo,
transition/composition, title create/update, subtitles
add/list/export plus the transcription gate, audio dB + loudness
dry-run, invalid-parameter range teaching, relink/proxy and the
Phase 4 tools/list. The mock (`tests/mcp/mock_server.py`) mirrors the
contract, including catalog ranges for `brightness.level` (-1..1,
default 0) and volume dB (-60..24, default 0).
