<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Packaging the Phase 18 Python scripts

Status: **proposal, not yet applied.** This document is the packaging
contract for the in-editor Python script library (Phase 18): where script
files install, what the proposed CMake install rules look like, and where
`python3` comes from on each platform. The install-rule snippets below are
proposed text for the coordinator to apply when the per-script directories
land — they are deliberately **not** wired into `data/scripts/CMakeLists.txt`
yet, because that file is being edited by the agents adding each script
(it already registers `auto-captions`, `split-scenes` and `userscripts`,
which are not in this tree yet; a configure of this snapshot would fail on
the missing directories until they merge).

Nothing here has been built or run on Windows/macOS/AppImage/Flatpak/Snap.
Per-platform claims are grounded in the recipes already in `packaging/`
and in the existing Python plumbing; the checklist at the end is what
proves each one.

## How scripts ship today (the basis)

The editor already runs Python scripts (Whisper/Vosk speech-to-text, SAM
automask, OTIO, GPU/package checks). Phase 18 reuses that plumbing instead
of inventing a second one:

| Piece | Today | Where |
|---|---|---|
| Install destination | `${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts[/<name>]`, i.e. `share/kdenlive/scripts/…` (macOS: `DATA_INSTALL_PREFIX` is empty, so `share/scripts/…` inside the bundle staging tree) | `data/scripts/CMakeLists.txt`, `data/scripts/{automask,vosk,whisper}/CMakeLists.txt`, root `CMakeLists.txt` |
| Runtime lookup | `QStandardPaths::locate(AppDataLocation, "scripts/<relpath>")`; missing file ⇒ "check your install" error | `AbstractPythonInterface::locateScript()` in `src/pythoninterfaces/abstractpythoninterface.cpp` |
| Interpreter | System `python3`/`pip3` found on `PATH` (Windows: `python`/`pip`), used to create **one shared venv** at `<AppLocalDataLocation>/venv` (`bin/` on Unix, `Scripts/` on Windows); scripts then run with the venv interpreter | `systemPythonExec()`, `venvPythonExecs()`, `getVenvBinPath()` in the same file |
| Version pinning | First line of a requirements file may be `#python3.9,python3.10,…`; the first listed interpreter found on `PATH` wins. **Non-Windows only** — the Windows branch skips this check entirely | `systemPythonExec()`; example: `data/scripts/whisper/requirements-whisper.txt` |
| Build-time dependency | None. There is no `find_package(Python…)` anywhere; Python is a pure **runtime** dependency, scripts are installed as data files with `install(FILES …)` (mode 0644, no exec bit — they are always invoked as `<interpreter> <script.py>`) | root `CMakeLists.txt` |
| Optional deps | `requirements*.txt` per feature (incl. `requirements-cudaNNN.txt` variants), pip-installed into the venv on demand from Settings, never at package-install time | `data/scripts/whisper/`, `data/scripts/automask/` |

Consequences Phase 18 must respect:

- A script that is not installed via the destination above is invisible to
  the editor, no matter how good it is. Install rule = registration.
- The install tree is read-only in every packaged form (Flatpak `/app`,
  Snap, AppImage mount, signed `.app`, MSIX). Scripts must never write
  next to themselves — including `__pycache__`. The runner should pass
  `-B` (or set `PYTHONPYCACHEPREFIX` to a writable dir, as the Snap
  already does); until it does, stdlib-only scripts should be single-file
  or tolerate a failed cache write (CPython does, silently).
- The shared venv is created lazily by the existing plugin machinery.
  A stdlib-only Phase 18 script must **not** force venv creation (slow,
  needs network/`ensurepip`): run it with the system interpreter directly,
  and only route scripts with declared third-party deps through the venv.

## Layout contract for a Phase 18 script

```
data/scripts/<script-id>/
    <entry>.py          # entry point named in manifest.json
    manifest.json       # id, parameters, entry point (installed)
    README.md           # user documentation (installed; shown in UI)
    requirements.txt    # OPTIONAL, only if third-party deps exist
    test_<entry>.py     # tests — NEVER installed
    CMakeLists.txt      # the install rule below
```

Rules:

- `<script-id>` is kebab-case and is the directory name, the manifest id
  and the install sub-directory. One script, one directory, no nesting.
- Entry scripts start with `#!/usr/bin/env python3` (house style; harmless
  on Windows, useful when run standalone for debugging).
- Stdlib-only is the default. A `requirements.txt` is a packaging cost
  (venv, network, per-platform wheels) and needs a reason in the README.
- No models, no venvs, no `__pycache__`/`.pyc`, no fixtures in the
  install set. Models download at runtime into `AppLocalDataLocation`
  like the existing Whisper/SAM flow.

## Proposed install rules

Per script, `data/scripts/<script-id>/CMakeLists.txt` — explicit file
list, same shape as `vosk`/`whisper`/`automask` today:

```cmake
# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 mcplive contributors

install(FILES
    <entry>.py
    manifest.json
    README.md
    # requirements.txt   # only if the script has third-party deps
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/<script-id>)
```

And one registration line in `data/scripts/CMakeLists.txt`, kept
alphabetical with the existing entries:

```cmake
add_subdirectory(<script-id>)
```

Why explicit lists, no `install(DIRECTORY …)` / `file(GLOB …)`:

- Tests, fixtures and `__pycache__` can never leak into the package.
- Adding a file to the shipped set is a reviewed, visible diff.
- It matches every existing script directory in the tree, so upstream
  reviewers see no new pattern.

`install(FILES …)`, not `install(PROGRAMS …)`: the editor always invokes
`<interpreter> <path>`; the exec bit is meaningless on Windows and inside
Flatpak/Snap, and `FILES` keeps modes uniform (0644).

User scripts are **not** installed by CMake at all. They live in a
writable directory under `AppLocalDataLocation` (proposed:
`<AppLocalDataLocation>/scripts-user/<script-id>/`, same layout contract).
Keep it separate from the bundled `scripts/` lookup path: if user files
could shadow `scripts/<id>/…` through `AppDataLocation` search order, a
stale user copy would silently override a fixed bundled script after an
upgrade. Separate directory, explicit precedence in the runner: bundled
and user scripts are listed side by side, ids must not collide.

## Where `python3` comes from, per platform

Version floor (proposal, needs coordinator sign-off): **Python ≥ 3.10**,
stdlib-only scripts written to that floor. It is the oldest version still
common on supported distros and in the existing `#python…` lists; anything
newer (3.12+ syntax) would silently break distro installs. Scripts with
deps keep using the `#python…` first-line pin in their requirements file
— and that mechanism should be extended to Windows, which currently
ignores it.

| Platform / channel | `python3` source | What packaging must guarantee |
|---|---|---|
| Linux distro package (deb/rpm/Arch) | System `python3` | Declare a **runtime** dependency: `python3` everywhere, plus `python3-venv` on Debian/Ubuntu (split package; without it `python3 -m venv` fails on missing `ensurepip` — the #1 support trap). Fedora/Arch ship venv in the main package. No build dependency. |
| AppImage (`packaging/linux/appimage/`) | **Host** `python3` — linuxdeploy does not bundle an interpreter, and the current recipe stages only our install tree | Phase 18 decision: require host Python ≥ 3.10 and fail with a clear message when absent/too old (cheap, honest), **or** bundle a standalone CPython (e.g. python-build-standalone) under `usr/lib/mcplive-python/` and point `systemPythonExec()` at it first (bigger image, version under our control, venv base survives host upgrades). Not decided; default to host + clear error until someone proves the bundle. Note the venv lives in `~/.local/share/kdenlive/venv` and outlives AppImage versions — `rebuildVenv()` already handles a broken interpreter symlink. |
| Flatpak (`packaging/linux/flatpak/`, `org.kde.Platform` 6.11) | The runtime's `python3` inside the sandbox — host Python is **not** visible even with `--filesystem=host` (that exposes files, not a usable interpreter+stdlib) | Must prove on a real build: runtime `python3` exists, `python3 -m venv` works in-sandbox (`ensurepip` present in the runtime?), pip can reach the network (`--share=network` is already a finish-arg), and the venv lands in the per-app data dir (`~/.var/app/<app-id>/data/…`), not reused from a native install. If `ensurepip` is missing in the runtime, stdlib-only scripts still work with the runtime interpreter directly; deps scripts need a bundled wheelhouse or a `pip --target` fallback — decide after the proof, not before. |
| Snap (`packaging/snap/snapcraft.yaml`) | Already solved upstream-style: `python-deps` part (core24, Python 3.12), `PYTHONPATH`/`PYTHONUSERBASE`/`PIP_USER`/`PYTHONPYCACHEPREFIX` set in the app environment | Phase 18 scripts ride along via the normal CMake install (`usr/share/kdenlive/scripts/…` in the snap). Watch the hard-coded `python3.12` in `PYTHONPATH` — it breaks silently on a base/core bump. Strict confinement: user scripts dir and venv must stay under `$SNAP_USER_COMMON`/`$SNAP_USER_DATA`; a script spawning `ffmpeg` gets the content-snap `ffmpeg-platform`, not host ffmpeg. |
| Windows (Craft → NSIS/MSIX, `packaging/windows/`) | **Unproven.** Code looks for `python`/`pip` on `PATH` and `venv/Scripts/`; Craft may or may not bundle a Python in the blueprint — nobody has checked | Two traps: (1) on a clean Windows, `python` on `PATH` is often the Microsoft Store stub that opens the Store instead of running; the runner must detect a non-functional interpreter (run `--version`, check output) rather than trusting `findExecutable`. (2) MSIX virtualises `AppLocalDataLocation`, so the venv is per-package — fine, but "delete the venv folder" support advice differs from NSIS. Proposal: prefer a Craft-bundled Python if the blueprint provides one; else require python.org Python ≥ 3.10 (with the `py` launcher as fallback lookup) and say so in the installer/README. The `#python…` version pin must be implemented for Windows before any deps script ships there. |
| macOS (Craft/Homebrew → `.app`/dmg, `packaging/macos/`) | **Unproven.** `/usr/bin/python3` on a clean Mac is a Command Line Tools stub that pops an install dialog — it is not a usable interpreter | Do not rely on system Python. Either bundle CPython in the `.app` (Craft does this for other KDE apps; scripts then install under `Contents/Resources/share/scripts/…` given the empty `DATA_INSTALL_PREFIX`, and the bundled interpreter must be found relative to the bundle, not `PATH`), or require a python.org/Homebrew Python and document it. Bundled is the only option that works for a notarized dmg handed to a non-developer. Universal2 vs per-arch wheels matter only for deps scripts; stdlib-only scripts are arch-neutral. Hardened runtime: spawning the bundled interpreter is fine, pip-installing unsigned wheels into the venv at runtime is the part to test on the notarized artifact. |

Cross-platform invariants, whatever the channel:

- Interpreter discovery order (proposed, runner-side): explicit setting →
  bundled interpreter (if the channel ships one) → venv interpreter (deps
  scripts only) → system `python3`/`python` on `PATH` → clear error
  naming what was looked for and where. Never a silent no-op.
- `pip install` happens only into the venv, only on user action, never at
  package install/upgrade time, never into the system Python
  (`--break-system-packages` is forbidden; PEP 668 distros will refuse
  anyway).
- One shared venv is the status quo (Whisper/SAM/Vosk already share it);
  Phase 18 deps join it, accepting version-conflict risk, until a real
  conflict forces per-script venvs. Requirements files should pin at
  least major versions so a future pip upgrade can't break a shipped
  script silently.
- Scripts must work when invoked from any cwd, with paths containing
  spaces/accents, and must emit machine-readable output on stdout with
  diagnostics on stderr (the MCP stdio channel depends on clean stdout
  discipline in the host process; script stdout is captured, but keep the
  same hygiene).

## Verification checklist (per channel, before claiming support)

- [ ] `cmake --install` into a staging prefix; `share/kdenlive/scripts/<id>/`
      contains exactly entry + manifest + README (+ requirements) — no
      tests, no `__pycache__`.
- [ ] Each bundled script runs standalone: `python3 -B <entry>.py --help`
      (or its manifest-declared smoke invocation) on the floor version.
- [ ] Editor (GUI and MCP) lists the script from the installed tree, runs
      it, and undo restores the timeline; deleting the installed script
      file produces the "check your install" error, not a crash.
- [ ] Python absent/too old: clear, actionable error (simulate by
      scrubbing `PATH`); on Windows, Store-stub `python` is detected.
- [ ] AppImage on a clean-ish host; Flatpak built with flatpak-builder
      (venv creation + one deps script + one stdlib script in-sandbox);
      Snap `snapcraft` build with the new script dirs present.
- [ ] Windows clean VM (NSIS and MSIX): interpreter discovery, venv
      creation under `Scripts/`, one stdlib + one deps script.
- [ ] macOS notarized dmg on a Mac without CLT/Homebrew Python: bundled
      interpreter path (if chosen) runs a script; no CLT dialog.
- [ ] Upgrade path: previous version's venv + user scripts survive;
      bundled script fixes are not shadowed by user copies.

## Open decisions for the coordinator

1. Bundle Python (AppImage/Windows/macOS) vs require system Python —
   size/maintenance vs "works on a clean machine". Recommendation:
   bundle on macOS, host-with-clear-error on AppImage, check what Craft
   already bundles on Windows before deciding.
2. Python floor: 3.10 proposed; confirm against the scripts other agents
   are writing (any 3.11+/3.12-only stdlib use raises the floor).
3. Shared venv (status quo) vs per-script venvs once Phase 18 deps land.
4. User-scripts directory name and id-collision policy
   (`scripts-user/` proposed above).
5. Extending the `#python…` requirements pin to Windows (currently
   Unix-only in `systemPythonExec()`).
