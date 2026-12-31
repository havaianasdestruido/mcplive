<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Split into Scenes (`split-scenes`)

Part of the mcplive **Fase 18** script library (Python scripts inside the
editor). Detects scene changes in a video with FFmpeg and splits it into
one file per scene, reporting the scene list as JSON.

The script is standalone and dependency-free (Python 3 standard library
only, plus the `ffmpeg`/`ffprobe` binaries the editor already requires),
so the editor UI, the MCP layer, and a human in a terminal can all invoke
it identically. [`manifest.json`](manifest.json) declares every parameter
in machine-readable form for the editor UI; this README is the human
reference. The two must be kept in sync.

## How it works

1. `ffprobe` reads the input's duration, resolution, frame rate, codec,
   and whether it has audio.
2. `ffmpeg` decodes the video once with
   `select='gt(scene,<threshold>)',metadata=print`. FFmpeg scores every
   frame from 0 to 1 by how different it is from the previous frame;
   frames scoring above the threshold become cut points, each with its
   timestamp and score.
3. Cuts are turned into a **gapless** scene list covering the whole
   file: scene *n* ends exactly where scene *n+1* starts, the first
   scene starts at 0, and the last ends at the media duration. Scenes
   shorter than `--min-scene-duration` are merged into a neighbour.
4. Unless `--detect-only` is given, each scene is written to its own
   file (`<prefix>_001.<container>`, `<prefix>_002.<container>`, …).
5. A JSON report (below) is printed to **stdout**. Progress and errors
   go to stderr, so stdout is always safe to parse.

If no cut passes the threshold, the result is a single scene spanning
the whole file — never an empty list.

## Usage

```sh
# Detect only: print the scene list as JSON, write nothing
python3 split_scenes.py clip.mp4 --detect-only

# Split into ./scenes/scene_001.mp4, scene_002.mp4, ...
python3 split_scenes.py clip.mp4 --output-dir scenes

# More sensitive detection, no scene shorter than 2 s, report to a file
python3 split_scenes.py clip.mp4 --threshold 0.25 \
    --min-scene-duration 2 --json scenes.json

# Fast lossless split (cuts snap to keyframes, see below)
python3 split_scenes.py clip.mp4 --copy-streams --container mkv
```

## Parameters

| Parameter | Default | Meaning |
|---|---|---|
| `input` (positional) | — | Video file to analyse/split. Must contain a video stream. |
| `--threshold 0..1` | `0.4` | Scene-score threshold for a cut. Lower = more, smaller scenes (catches fades and fast motion); higher = only hard cuts. `0.3`–`0.5` suits most footage. |
| `--min-scene-duration SECONDS` | `1.0` | Scenes shorter than this merge into a neighbour (a too-short tail merges into the previous scene). `0` disables merging. |
| `--output-dir DIR` | `.` | Directory for the scene files; created if missing. |
| `--prefix NAME` | `scene` | Filename prefix: `<prefix>_001.mp4`, … Padding grows past 999 scenes. Letters, digits, `.`, `_`, `-` only. |
| `--container EXT` | `mp4` | Output container/extension, e.g. `mp4`, `mkv`, `mov`. |
| `--detect-only` | off | Detect and report only; write no video files (`output_file` is `null` in the JSON). |
| `--copy-streams` | off | Stream-copy instead of re-encoding: fast and lossless, but each file starts at the nearest keyframe at or before the cut, so it may include a few frames of the previous scene. |
| `--crf 0..51` | `18` | libx264 quality when re-encoding (ignored with `--copy-streams`). Lower = better quality, bigger files. |
| `--preset NAME` | `medium` | libx264 preset when re-encoding (ignored with `--copy-streams`). |
| `--no-audio` | off | Drop the audio track from the scene files. |
| `--overwrite` | off | Replace existing scene files. Without it, the script refuses to run if any planned output already exists — checked for **all** scenes before writing anything. |
| `--json PATH` | — | Also write the JSON report to this file. |
| `--ffmpeg PATH` / `--ffprobe PATH` | from `PATH` | Explicit binary locations (e.g. the editor's bundled FFmpeg). |

By default scenes are re-encoded (libx264 + AAC) with frame-accurate
cuts at the detected timestamps. Use `--copy-streams` when speed or
losslessness matters more than exact cut points.

## JSON output

```json
{
  "schema_version": 1,
  "tool": "split-scenes",
  "tool_version": "1.0.0",
  "input": {
    "path": "clip.mp4",
    "duration": 8.0,
    "width": 1920,
    "height": 1080,
    "fps": 25.0,
    "video_codec": "h264",
    "has_audio": true
  },
  "parameters": {
    "threshold": 0.4,
    "min_scene_duration": 1.0,
    "detect_only": false,
    "copy_streams": false,
    "container": "mp4",
    "prefix": "scene",
    "output_dir": "scenes",
    "include_audio": true,
    "crf": 18,
    "preset": "medium"
  },
  "scene_count": 3,
  "scenes": [
    {"index": 1, "start": 0.0, "end": 2.0, "duration": 2.0,
     "score": null, "output_file": "scene_001.mp4"},
    {"index": 2, "start": 2.0, "end": 5.0, "duration": 3.0,
     "score": 0.913254, "output_file": "scene_002.mp4"},
    {"index": 3, "start": 5.0, "end": 8.0, "duration": 3.0,
     "score": 0.5, "output_file": "scene_003.mp4"}
  ]
}
```

Field notes:

- All times are seconds (floats, microsecond precision).
- `score` is the FFmpeg scene score of the cut that **opened** the
  scene; it is `null` for the first scene, which always starts at 0.
- Scenes are gapless and ordered; `duration` always equals `end - start`.
- `output_file` is a bare filename inside `parameters.output_dir`, or
  `null` with `--detect-only`.
- `parameters.crf`/`preset` are `null` with `--copy-streams`, and
  `parameters.output_dir` is `null` with `--detect-only`.

Exit codes: `0` success, `1` runtime failure (missing input/tool,
ffmpeg error, refused overwrite), `2` invalid arguments.

## Limitations

- Detection is purely visual and frame-to-frame: slow dissolves may
  score below any reasonable threshold, and strobes/camera flashes can
  register as cuts. FFmpeg's scene score is luma-based, so a cut that
  changes only colour at equal brightness (e.g. pure red to a
  same-luma green) can be missed entirely. Tune `--threshold` and
  `--min-scene-duration` per footage; `--detect-only` makes tuning
  cheap.
- Only the first video stream is analysed, and at most one audio track
  is carried into the scene files.
- Re-encoding always produces H.264/AAC regardless of the source codec;
  use `--copy-streams` (with a compatible container) to preserve codecs.

## Tests

Pure helpers (metadata parsing, scene building, naming) are covered by
unit tests that need no FFmpeg:

```sh
python3 -m unittest test_split_scenes -v
```
