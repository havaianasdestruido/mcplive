<!-- SPDX-FileCopyrightText: 2026 Kdenlive contributors -->
<!-- SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL -->

# Golden frames — render benchmark (Phase 16)

This directory holds the reference ("golden") frames of the 5-second render
benchmark project. CI renders the project on every PR and compares **every**
frame against the frames stored here; a divergence beyond the agreed
tolerance fails the PR with visual evidence.

**This directory intentionally ships without frames.** No placeholder or
synthetic PNGs: a fake reference would either fail every render or, worse,
train everyone to ignore the check. The first real set is created from a
real render of the benchmark project, through the procedure below, in its
own reviewed commit.

## Contents (once populated)

| File | Meaning |
|---|---|
| `frame_0001.png`, `frame_0002.png`, … | Reference frames, one per rendered frame, gapless numbering |
| `manifest.json` | SHA-256, size and dimensions of every frame, plus the application/render `version`, UTC `generated_at` date and the `reason` for the update; previous updates are kept in its `history` |
| `README.md`, `.gitattributes` | This file; binary/text handling rules |

Never edit `manifest.json` by hand and never drop PNGs in here directly —
both bypass the integrity record the CI relies on. Use the tool.

## Updating the golden frames

Updating the reference is an explicit, reviewed act. It is how a rendering
change gets *accepted*, so it must never be done just to turn a red CI
green: first understand why the frames diverged, then decide the new output
is correct.

```sh
# 1. Render the benchmark project to a scratch directory of PNG frames
#    (frame_0001.png ... frame_NNNN.png), outside this directory.

# 2. Preview what would change (validates the PNGs, writes nothing):
python3 tests/render-benchmark/update_golden.py update \
    --source /path/to/rendered/frames \
    --version "mcplive <version> (<git-sha>)" \
    --reason "why the reference is changing, e.g. PR #123 changes X" \
    --dry-run

# 3. Apply. Replacing an existing set additionally requires
#    --force-overwrite; without it the tool refuses.
python3 tests/render-benchmark/update_golden.py update \
    --source /path/to/rendered/frames \
    --version "mcplive <version> (<git-sha>)" \
    --reason "why the reference is changing, e.g. PR #123 changes X" \
    --force-overwrite

# 4. Verify integrity at any time (also what CI should run before comparing):
python3 tests/render-benchmark/update_golden.py verify
```

The tool refuses, among other things: missing/short/generic `--reason`,
missing `--version`, overwriting without `--force-overwrite`, running under
CI (unless a manually dispatched job passes `--allow-ci`), non-PNG or
truncated/corrupt frames, mixed frame dimensions, gaps in the frame
numbering, symlinked frames, and a source inside (or equal to) this
directory. If the new frames are identical to the current set it writes
nothing. The swap is staged with a backup and verified before it commits,
so a failed update leaves the previous set intact.

## Review checklist for a golden-update PR

- [ ] The PR description and the manifest `reason` say *why* the render
      output legitimately changed (link the change that caused it).
- [ ] The frame diff was actually looked at (before/after), not just the
      file count; the change matches the stated reason and nothing else
      moved.
- [ ] `manifest.json` is committed together with the frames, its `version`
      matches the build that rendered them, and `update_golden.py verify`
      passes.
- [ ] The update is not bundled with unrelated changes, so it can be
      reverted on its own if the new reference turns out to be wrong.

## Size note

A 5-second clip is 125–150 frames; at full HD the PNG set can reach tens of
megabytes. Before committing the first real set, decide deliberately:
render resolution/fps for the benchmark, and whether the frames belong in
Git LFS. `.gitattributes` here only marks PNGs as binary (no line-ending
conversion, no text diff/merge); it does **not** enable LFS, because that
is a repository-wide decision, not something to smuggle in with the first
frame commit.
