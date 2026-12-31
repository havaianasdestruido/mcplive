# Normalize Loudness (LUFS)

Phase 18 in-editor script. Measures the integrated loudness (LUFS) and true
peak of each selected clip/file with FFmpeg's `loudnorm` filter (EBU R128)
and computes the **constant gain** that brings it to a target loudness
without letting true peaks pass a ceiling. It emits a JSON **plan**; the
editor runner / MCP layer previews that plan (dry-run) and applies it as
ordinary, undoable volume changes. The script itself never edits a project.

Why a constant gain instead of dynamic normalization: dynamics, pumping and
transients stay exactly as recorded — only the level moves. When the
true-peak ceiling prevents reaching the target with a constant gain, the
plan says so in `warnings` and `linear: false` instead of silently
compressing; reaching the target then is a limiter/compressor decision for
the user.

## Requirements

- `python3` (standard library only)
- `ffmpeg` on `PATH` with the `loudnorm` filter (or pass `--ffmpeg PATH`)

## Usage

```sh
# Plan for files (default target: -14 LUFS, -1 dBTP — YouTube/Reels/TikTok)
python3 normalize_loudness.py voice.wav music.mp3 --pretty

# Podcast target, plan written to a file
python3 normalize_loudness.py episode.wav --preset podcast --plan-out plan.json

# Timeline clips: ids and in/out are preserved in the plan
python3 normalize_loudness.py --input-json examples/clips.example.json

# Outside the editor: also render normalized copies (2nd linear loudnorm pass)
python3 normalize_loudness.py voice.wav --apply-dir normalized/
```

### Parameters

| Parameter | Default | Range | Meaning |
|---|---|---|---|
| `--preset` | — | youtube, reels, tiktok, podcast, streaming, broadcast | -14 LUFS (youtube/reels/tiktok/streaming), -16 (podcast), -23 (broadcast, EBU R128); all -1 dBTP. Explicit flags override. |
| `--target-lufs` | -14 | -70..-5 | Integrated loudness target. |
| `--true-peak` | -1 | -9..0 | True-peak ceiling (dBTP); gain is reduced, with a warning, rather than breaching it. |
| `--lra` | 11 | 1..50 | Loudness-range target for loudnorm; affects only `--apply-dir` renders. |
| `--max-gain-db` | 24 | — | Safety clamp against near-silent/wrong tracks. |
| `--min-gain-db` | -60 | — | Safety clamp in the other direction. |
| `--dual-mono` | off | — | Treat mono as dual-mono (+3 LU), for broadcast delivery. |
| `--input-json` | — | — | `{"clips":[{"source":…,"clip_id":…,"start_seconds":…,"duration_seconds":…}]}`; measurement honors start/duration, so only the used part of the source counts. |
| `--plan-out` | stdout | — | Write the plan JSON to a file. |
| `--apply-dir` | — | — | Also render normalized copies (video copied, audio loudnorm-linear at 48 kHz). Plan is still emitted. |
| `--ffmpeg` / `--timeout` | PATH / 600 s | — | Binary override / per-file timeout. |

The same parameters are declared in `manifest.json` (schema
`mcplive.script/1`) so the editor UI and MCP can expose identical controls.

## Plan format (`mcplive.script-plan/1`)

```json
{
  "schema": "mcplive.script-plan/1",
  "script": "normalize-loudness",
  "version": 1,
  "dry_run": true,
  "parameters": {"preset": null, "target_lufs": -14.0, "true_peak_dbtp": -1.0,
                 "lra_lu": 11.0, "max_gain_db": 24.0, "min_gain_db": -60.0,
                 "dual_mono": false},
  "operations": [{
    "type": "set_volume_db",
    "mode": "relative_gain",
    "gain_db": 6.42,
    "linear": true,
    "source": "/media/voice-take2.wav",
    "clip_id": "clip:12",
    "measured":  {"integrated_lufs": -20.42, "true_peak_dbtp": -9.1,
                  "lra_lu": 6.2, "threshold_lufs": -30.8},
    "predicted": {"integrated_lufs": -14.0, "true_peak_dbtp": -2.68},
    "warnings": []
  }],
  "errors": [],
  "summary": {"requested": 1, "planned": 1, "failed": 0}
}
```

Applying a plan = for each operation, add `gain_db` to that clip's volume
(the existing `audio_edit` MCP action already speaks dB); one undo step for
the whole plan. `predicted` is exact for a constant gain, not an estimate.

## Failure behaviour

Failures are per-input and teaching, never a traceback: silence/near-silence
("not measurable — set volume manually"), missing audio stream, missing
ffmpeg, and timeouts land in `errors[]` while the other inputs still get
planned. Exit codes: `0` all planned, `2` bad usage/parameter range, `3`
nothing could be planned, `4` partial success.

## Notes / limits

- Measurement is over the whole file unless `start_seconds` /
  `duration_seconds` are given (timeline in/out). Whole-file measurement of
  a clip that is only partly used can mislead — pass the range.
- Each clip is normalized independently; this does not balance a mix
  (voice vs. music). For ducking/balance see the `audio_edit` MCP tool.
- `--apply-dir` renders use loudnorm's linear mode with the measured
  values; if linear is impossible FFmpeg falls back to dynamic internally,
  which the plan's `linear: false` + warning already flagged.
