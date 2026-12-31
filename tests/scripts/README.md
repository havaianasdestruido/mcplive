# Phase 18 — editor script tests

Tests for the ready-made Python scripts that run inside the editor
(PLAN.md, Fase 18): cutting silences, reframing following face/hand, the
manifest that describes each script and its parameters, and the
error/traceback behaviour required of the host ("erro com traceback
legível sem derrubar o editor").

## Run

```sh
python3 tests/scripts/run_tests.py -v        # everything
python3 tests/scripts/run_tests.py -k silence
```

Stdlib `unittest` only (no pytest needed). `jsonschema` is used for full
schema validation when installed; otherwise a narrower fallback validator
runs and the schema-validity test skips. `ffmpeg`/`ffprobe` on PATH are
required for the synthetic-media tests, which skip without them. All
media is generated on the fly with ffmpeg lavfi (tone/silence layouts, a
moving white box) — no binary fixtures in the repo. To register with
ctest, the integrator adds `add_subdirectory(scripts)` to
`tests/CMakeLists.txt` (see `CMakeLists.txt` here).

## Contract under test

A ready-made script is a directory containing a manifest
(`manifest.json`, validated against `manifest.schema.json` here) and a
Python entrypoint. The entrypoint is run as

```sh
python3 <entrypoint> --input <media-or-json> --output <result.json> \
    --params '<json object>'
```

and must write a JSON object result to `--output` (stdout JSON is also
accepted) and exit 0. On failure it exits non-zero with a Python traceback
on stderr; the host must surface type + message + traceback and keep
running. `support.run_script()` models that host boundary — it never
raises for script errors — so `test_error_handling.py` pins the behaviour
the editor/MCP layers must reproduce (runtime exception, syntax error,
non-zero exit, garbage output, hang/timeout, huge stderr, crash-then-next
script).

Manifest rules pinned by `test_manifests.py`: kebab-case `id`, semver
`version`, relative `.py` entrypoint with no `..`/absolute paths and the
file present, declared permissions from a fixed vocabulary, every
parameter documented and typed, defaults inside `[min, max]` / among enum
`choices`, no duplicate parameter names, examples referencing real
parameters with in-range values.

## Fixtures vs. shipped scripts

`fixtures/reference_scripts/` contains oracle implementations of
silence-cut (ffmpeg `silencedetect`) and reframe-follow (crop maths from
subject points; the shipped script gets points from a Fase 15 model).
They exist so the contract is exercised end-to-end with synthetic media
whose ground truth is known exactly. They are **not** the shipped
library.

To validate the shipped library once it lands:

```sh
MCPLIVE_SCRIPTS_DIR=<dir with shipped scripts> \
MCPLIVE_SCRIPT_SCHEMA=<shipped schema, optional> \
python3 tests/scripts/run_tests.py -k discovery
```

`test_discovery.py` then requires every `manifest.json` /
`*.manifest.json` under that directory to validate, entrypoints to exist,
and ids to be unique. Without the env var it scans the repo tree
(fixtures excluded) and skips with an explicit message when no shipped
manifest exists yet — it never passes on fixtures while claiming the real
scripts were checked. If the shipped manifest format differs from
`manifest.schema.json`, update the schema/fixtures here in the same
change; the semantic checks in `support.semantic_errors()` are
format-level rules (ranges, duplicates, examples) that should survive
such a change.
