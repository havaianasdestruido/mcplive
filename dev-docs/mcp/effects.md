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
| `keyframes` | `set`, `list`, `remove`, `move` | Per (clip, effect, parameter); frames `0..clip duration-1`; interpolation `linear`/`smooth`/`smooth_natural`/`hold` plus easing variants (`bounce_in/out`, `cubic_in/out`, `exponential_in/out`, `circular_in/out`, `elastic_in/out`); values are raw MLT units validated against the parameter range (rect/point/color string forms; roto unsupported); `list` is paginated (`limit`/`offset`, capped echo with `keyframes_total`/`keyframes_truncated`); `remove` needs `confirm_token`. |
| `title_edit` | `create`, `update`, `get` | Editable bin title clip (never a baked image), inserted with `clip_insert`; templates `simple` and `lower-third`; text/font/size/color/position. `update` rewrites only the fields passed (`subtitle_text: ""` clears, no-op reports `changed: false`); fields that do not apply to the action are errors; colors are `#RGB`/`#RRGGBB`/`#RRGGBBAA`. |
| `subtitles` | `list`, `import`, `export`, `add`, `update`, `remove`, `style`, `from_transcription` | Import SRT/WebVTT/ASS/SBV, export SRT/WebVTT (chronological, escaped; overwriting needs `overwrite: true` + `confirm_token`); times in integer frames; cue text up to 4000 chars, style colors exactly `#RRGGBB`. `from_transcription` is a Phase 6 job and returns a clear error. |
| `audio_edit` | `get`, `set_volume`, `set_pan`, `set_fade`, `set_mute`, `set_solo`, `loudness_measure`, `loudness_adjust`, `ducking`, `extract_audio` | Volume in dB (-100..50), pan -1..1, fades 0..clip duration; `set_volume`/`set_pan` replace any keyframed envelope (`replaced_keyframes`); solo unmutes the soloed track and mutes the other audio tracks; loudness in LUFS (`dry_run` shows measured LUFS and `would_apply_db`); ducking is simplified keyframe-based gain from a voice track (see below); `extract_audio` overwriting a file needs `confirm_token`. |
| `media_relink` | `relink`, `relink_all_missing` | One clip by path, or every missing clip searched in a folder; paths obey allowed-roots. |
| `media_proxy` | `enable`, `disable`, `status` | Proxy state per clip/project. |

Read actions inside write tools (`preset_list`, `keyframes list`,
`subtitles list`, `title_edit get`, `audio_edit get`,
`loudness_measure`, `media_proxy status`) do not bump the revision
and are allowed in `read-only` mode; they still honor
`expected_revision` when one is passed.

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

`loudness_measure` reports integrated LUFS and true peak for a
clip's whole source file (ffmpeg loudnorm; clip in/out trimming is
not applied). `loudness_adjust` with `target_lufs` (-50..-10)
applies the gain difference as the clip volume, replacing the
current level, in one undo step; the gain is not capped against
true peak, so it can clip. With `dry_run: true` it reports measured
LUFS, `true_peak_dbtp`, target and `would_apply_db` without changing
anything — always dry-run first and check
`true_peak_dbtp + would_apply_db`.

Ducking is deliberately simplified: given a music `track_id` and a
`voice_track_id` (both must be audio tracks, and different), it
replaces the music track volume envelope with static keyframes that
lower the music while voice clips are present (0 dB outside voice
spans, `amount_db` inside). It is not sidechain compression and does
not react to actual voice level; the result is ordinary keyframes
the user can inspect and undo.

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
Phase 4 tools/list. Cases 85–88 pin the stability contract of
`audio_edit`, `subtitles`, `title_edit` and `keyframes` (strict
types, confirm flows, pagination, field applicability). The mock (`tests/mcp/mock_server.py`) mirrors the
contract, including catalog ranges for `brightness.level` (-1..1,
default 0) and volume dB (-60..24, default 0).
