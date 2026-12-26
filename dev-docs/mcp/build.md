<!--
SPDX-FileCopyrightText: 2026 mcplive contributors
SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
-->

# Building mcplive for MCP development

This document is the reproducible development build for the **mcplive** fork
(Kdenlive + native MCP support, see `PLAN.md` in the repository root). It does
not replace [`../build.md`](../build.md), which remains the upstream reference
for dependency installation on each platform; it pins down what the MCP work
needs, which flags matter, how to run the tests, and — just as important —
where this tree **cannot** be built with distribution packages alone.

Base this was written against: `master` @ `1814c8f`, Kdenlive dev 27.03.70.

## 1. Hard requirements (from the top-level `CMakeLists.txt`)

These are enforced at configure time with `REQUIRED` / minimum versions.
Anything older fails the configure step, it does not degrade gracefully.

| Dependency | Minimum | Notes |
|---|---|---|
| CMake | 3.16 declared | In practice use the newest your distro/Craft provides; ECM 6.21 expects a modern CMake |
| ECM (Extra CMake Modules) | 6.21.0 | `find_package(ECM 6.21.0 REQUIRED CONFIG)` — same version as KF |
| Qt | **6.10.0** | Components: Core, Widgets, Svg, Quick, QuickControls2, QuickWidgets, Concurrent, Multimedia, MultimediaWidgets, NetworkAuth, SvgWidgets, Xml; DBus on Linux/BSD (see `USE_DBUS`) |
| KDE Frameworks 6 | **6.21.0** | I18n, Archive, Bookmarks, Codecs, CoreAddons, Config, ConfigWidgets, KIO, WidgetsAddons, NotifyConfig, NewStuff, XmlGui, Notifications, GuiAddons, TextWidgets, IconThemes, Solid, FileMetaData, Purpose; Crash optional; DBusAddons with `USE_DBUS` |
| MLT | **7.42.0** | `find_package(Mlt7 7.42 REQUIRED COMPONENTS xml)`; must be built with the Qt6 module (`MOD_QT6=ON`, `MOD_GLAXNIMATE_QT6=ON`) |
| KDDockWidgets-qt6 | 2.4.0 | Frequently the first thing missing from distros; see §4.3 |
| FFmpeg | (no version pinned) | Components AVFORMAT, AVCODEC, SWRESAMPLE, AVUTIL |
| OpenTimelineIO | 0.18.0 strongly recommended | Version cannot be enforced yet (no `VersionConfig.cmake` upstream); also requires Imath |
| Compiler | C++17-capable at minimum | The app builds with the ECM/KDE compiler settings (C++20-ish); most test targets are pinned to C++14, but the MCP contract headers use `std::optional`, so `mcptest` is registered as C++17 (see `tests/CMakeLists.txt`) |

Check what you have before configuring:

```bash
cmake --version
qtpaths6 --qt-version        # or: qmake6 --version
melt --version               # MLT version
pkg-config --modversion mlt-framework-7
ls /usr/lib/*/cmake | grep -E '^(Qt6|KF6)'   # distro layout varies
```

If Qt < 6.10, KF < 6.21 or MLT < 7.42, stop: distribution packages will not
configure this tree. Use Craft (§3) or build the missing pieces (§4).

## 2. Where this does *not* build out of the box

Be explicit about this, because it wastes the most time:

- **Ubuntu 24.04 LTS and derivatives** (and anything of that vintage):
  Qt, KF6 and MLT in the archive are all below the minimums above, and
  KDDockWidgets-qt6 2.4 is not packaged. Verified on 2026-12-26 on an
  Ubuntu 24.04.5 machine: no `qmake6`/`qtpaths6`, no `melt`, no Ninja,
  CMake 3.28 and g++ 13 only — a full build is impossible there without
  Craft or a from-source dependency stack. Upstream `../build.md` lists
  **Ubuntu 26.04+ and Arch Linux** as the supported distributions.
- **Generic CI runners** (e.g. stock GitHub-hosted images) have the same
  problem: the image's Qt/KF/MLT are too old. CI for this fork needs either
  a Craft-based job, a container based on a rolling/new-enough distro
  (Arch, Ubuntu 26.04+, KDE neon / openSUSE Tumbleweed class), or a cached
  from-source dependency prefix. A plain `apt install` job will fail at
  `find_package(ECM 6.21)` / `find_package(Qt6 6.10)`.
- **Headless machines** can build and run the model tests and (once landed)
  `kdenlive --mcp`, but the test bootstrap (`tests/TestMain.cpp`) creates a
  `QApplication`, so run tests with `QT_QPA_PLATFORM=offscreen` when there is
  no display. Do not switch the bootstrap to `QCoreApplication` to "fix"
  this; model code references widgets in error paths.
- **Windows/macOS**: only via Craft (§3). There is no supported
  distribution-package path.

## 3. Path A — KDE Craft (recommended for a first build)

[Craft](https://community.kde.org/Craft) builds Kdenlive and its whole
dependency stack (Qt, KF6, MLT, KDDockWidgets, FFmpeg, OTIO) on Linux,
Windows and macOS, and is how upstream produces AppImage/exe/dmg packages
(see `../packaging.md`).

```bash
# 1. Set up Craft: https://community.kde.org/Craft#Setting_up_Craft
#    (on Windows, choose MinGW as compiler)
# 2. Build Kdenlive master with debug symbols:
craft --option kdenlive.version=master --buildtype Debug kdenlive
# 3. Inside the Craft environment:
kdenlive
```

Caveat for this fork: the stock Craft blueprint builds **upstream**
Kdenlive. To build **mcplive**, the blueprint must be pointed at this
repository / your local checkout (blueprint source override or a local
blueprint). That wiring is not verified yet in Phase 0 — treat "Craft gives
me a working dependency prefix and toolchain" as the proven part, and check
the current Craft documentation for building a local checkout before
assuming a one-liner builds the fork. Once the Craft prefix exists, §5's
manual CMake configure can also be run inside the Craft environment against
a local mcplive checkout, which is the setup MCP development actually wants
(edit → rebuild only mcplive → retest).

Packaging, for reference: `craft --target=master --package kdenlive`
(output in `CraftRoot/tmp`).

## 4. Path B — distribution packages + from-source gaps (Linux)

Supported starting points per upstream: Ubuntu 26.04+ or Arch Linux.
Full package lists live in [`../build.md`](../build.md); the short version:

```bash
# Tooling (Debian/Ubuntu)
sudo apt install build-essential git cmake extra-cmake-modules libsm-dev \
                 clang-format ninja-build
# Arch
sudo pacman -S base-devel git cmake extra-cmake-modules libx11 ninja

# Let the distro pull the dependency set (needs deb-src enabled on Ubuntu)
sudo apt build-dep mlt kdenlive
# Arch (needs expac):  sudo pacman -S $(expac -S "%D" mlt) $(expac -S "%D" kdenlive)
# Fedora:              dnf builddep mlt kdenlive
# openSUSE:            zypper source-install --build-deps-only mlt kdenlive
```

Remove the distribution `kdenlive`/`kdenlive-data` packages first to avoid
conflicts with the build you are about to install.

### 4.1 Qt / KF6

If `apt build-dep` did not already provide them at the required versions,
install the Qt6 modules and KF6 development packages listed in
`../build.md` ("install the dependencies explicitly"). Then re-check the
versions with the commands in §1 — on an older distro this is where the
path ends and Craft (§3) becomes mandatory.

### 4.2 MLT (build it yourself unless the distro ships ≥ 7.42)

```bash
melt --version   # if >= 7.42 with Qt6 module, distro packages are fine:
                 #   sudo apt install libmlt++-dev libmlt-dev melt
# Otherwise remove distro MLT dev packages and build:
sudo apt remove libmlt++-dev libmlt-dev melt
sudo apt install libxml++2.6-dev libavformat-dev libswscale-dev \
  libavfilter-dev libavutil-dev libavdevice-dev libsdl1.2-dev \
  librtaudio-dev libsox-dev libsamplerate0-dev librubberband-dev \
  libebur128-dev libarchive-dev frei0r-plugins-dev liblilv-dev
git clone --recurse-submodules https://github.com/mltframework/mlt.git
cd mlt && mkdir build && cd build
cmake .. -GNinja -DMOD_QT=OFF -DMOD_QT6=ON -DMOD_GLAXNIMATE=OFF \
         -DMOD_GLAXNIMATE_QT6=ON -DMOD_RNNOISE=OFF
ninja -j"$JOBS" && sudo ninja install
```

### 4.3 KDDockWidgets (≥ 2.4.0, Qt6)

```bash
sudo apt install kddockwidgets-qt6   # only if your distro ships >= 2.4
# Otherwise:
git clone https://github.com/KDAB/KDDockWidgets.git
cd KDDockWidgets && mkdir build && cd build
cmake .. -GNinja -DKDDockWidgets_QT6=ON -DKDDockWidgets_FRONTENDS=qtwidgets
ninja -j"$JOBS" && sudo ninja install
```

If CMake later cannot find `KDDockWidgets-qt6`, point it at the install
prefix, e.g. `-DCMAKE_FIND_ROOT_PATH=/usr/local/KDAB/KDDockWidgets-2.5.0`
(adjust to the version you actually installed).

## 5. Configure and build mcplive

```bash
git clone https://github.com/havaianasdestruido/mcplive.git
cd mcplive
mkdir build && cd build
cmake .. -GNinja \
  -DCMAKE_INSTALL_PREFIX=/usr/local \
  -DKDE_INSTALL_USE_QT_SYS_PATHS=ON \
  -DRELEASE_BUILD=OFF \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTING=ON \
  -DBUILD_MCP=ON
ninja -j"$JOBS"
sudo ninja install
```

Notes that matter:

- **`ninja install` is required**, not optional: without it the effect
  definitions are not installed and the editor (and tests that load
  effects) cannot use them.
- `BUILD_MCP` is introduced by the Phase 0 MCP integration
  (`src/mcp/` + CLI wiring). On a tree where it does not exist yet, CMake
  only warns about an unused variable; once it exists it defaults ON in
  this fork. `-DBUILD_MCP=OFF` must keep producing a plain Kdenlive build —
  that is a Phase 0 acceptance property, and `tests/CMakeLists.txt` guards
  `mcptest` accordingly.
- If you install to a user-writable prefix and do not want root, set
  `-DKDE_INSTALL_USE_QT_SYS_PATHS=OFF`; otherwise some Qt plugins (e.g. the
  MLT thumbnailer) install into system Qt paths.
- Running from the build tree: source the generated environment script
  first (`. prefix.sh` inside `build/`), then `kdenlive`. For the MCP
  headless mode once it lands: `QT_QPA_PLATFORM=offscreen kdenlive --mcp`
  (stdout is the JSON-RPC channel — logs must go to stderr).

### Useful flags

| Flag | Effect |
|---|---|
| `-DCMAKE_BUILD_TYPE=Debug` / `RelWithDebInfo` | Debug symbols for crash logs/analyzers; `RelWithDebInfo` is the practical default for MCP work |
| `-DRELEASE_BUILD=OFF` | Keep the git revision in the version string (dev builds) |
| `-DBUILD_TESTING=ON` | Build the Catch2 test executables + benchmark/appium dirs (default ON) |
| `-DBUILD_MCP=ON/OFF` | MCP module (Phase 0 integration; see above) |
| `-DUSE_DBUS=ON/OFF` | DBus components; default ON on Linux/BSD, OFF elsewhere |
| `-DCMAKE_CXX_COMPILER_LAUNCHER=ccache` | Much faster rebuilds |
| `-DCMAKE_DISABLE_PRECOMPILE_HEADERS=ON` | Disable PCH if it causes trouble on your toolchain |
| `-DECM_ENABLE_SANITIZERS='address'` (with clang) | AddressSanitizer build for memory debugging |
| `-DBUILD_FUZZING=ON -DCMAKE_CXX_COMPILER=/usr/bin/clang++` | Fuzzing target (clang only) |
| `-DBUILD_QCH=ON` | Qt Help (`.qch`) API docs for Qt Creator/KDevelop |
| `-DKDE_INSTALL_USE_QT_SYS_PATHS=OFF` | Keep Qt plugins inside your prefix (no root install) |
| `-DCMAKE_FIND_ROOT_PATH=<prefix>` | Help CMake find a from-source KDDockWidgets/MLT prefix |

## 6. Running the tests

Tests are Catch2, one executable per file under `tests/`, registered with
`ecm_add_test` and linked against `kdenliveLib` + `kdenliveTestSupport`
(`tests/TestMain.cpp` is the headless bootstrap: `QApplication`,
`MLT_REPOSITORY_DENY=libmltqt:libmltglaxnimate`, `Core::build(testMode=true)`).

```bash
cd build
QT_QPA_PLATFORM=offscreen ctest --output-on-failure          # everything
QT_QPA_PLATFORM=offscreen ctest -R mcptest --output-on-failure  # MCP only
```

Or run a test binary directly (Catch2 filters apply). Run it from the
build directory: the bootstrap loads fixtures via paths relative to it
(e.g. `../tests/dataset/blue.mp4`), so invoking the binary from an
arbitrary working directory can fail for unrelated reasons. Prefer `ctest`,
which sets the working directory up correctly.

```bash
cd build
QT_QPA_PLATFORM=offscreen ./tests/mcptest "[MCP]"
QT_QPA_PLATFORM=offscreen ./tests/mcptest --list-tests
```

`mcptest` covers the Phase 0 protocol contract (`Mcp::Server`:
`initialize`, `server/discover`, `tools/list`, `tools/call app_status`,
unknown method) and `Mcp::IdRegistry`. It is registered only when the MCP
headers exist in the tree and `BUILD_MCP` is not OFF, so a plain upstream
build without `src/mcp/` still configures.

### Protocol harness (`tests/mcp/`)

The golden-JSON protocol harness lives in `tests/mcp/` (Python, Phase 0).
It drives a built binary over stdio and compares JSON-RPC responses against
golden files; see the README/entry point in that directory for the exact
invocation. It needs a built `kdenlive` with `--mcp` support and Python 3;
it does not need a display (`QT_QPA_PLATFORM=offscreen`). Until the harness
and the `--mcp` mode are integrated, the Catch2 `mcptest` above is the
executable contract test, and the MCP Inspector
(`npx @modelcontextprotocol/inspector`) is the manual check that stdout
carries nothing but JSON-RPC.

## 7. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `Could not find ECM 6.21` or Qt version error at configure | Distro too old (§2). Craft or newer distro; do not lower the minimums in `CMakeLists.txt` |
| `KDDockWidgets-qt6` config not found | Build it (§4.3) and/or pass `-DCMAKE_FIND_ROOT_PATH=...` |
| MLT found but too old / missing Qt6 module | Rebuild MLT (§4.2) with `MOD_QT6=ON`; remove distro MLT dev packages first |
| Editor starts but has no effects | You skipped `ninja install` (§5) |
| Tests crash/abort immediately without display | `QT_QPA_PLATFORM=offscreen` (§2, §6) |
| Test binary cannot find dataset files | Run via `ctest` or from the `build/` directory (§6) |
| MCP client desyncs / JSON parse errors on stdout | Something logged to stdout in `--mcp` mode; all Qt/MLT logging must be redirected to stderr before init (Phase 0 requirement) |
| `BUILD_MCP` reported as unused variable | Tree predates the Phase 0 integration; harmless until `src/mcp/` lands |

## 8. Phase 0 verification checklist

- [x] Configure succeeds with the versions in §1 (record `cmake --version`,
      Qt, KF, MLT versions used).
- [x] `ninja` + `ninja install` complete; `kdenlive` starts from `prefix.sh`.
- [x] `ctest` on the integrated tree: 41/42 pass in the Arch container (Qt 6.12.1/KF 6.33/MLT 7.42.0, 2026-12-26); only upstream `titlertest` fails headless (gradient pixel mismatch), unrelated to MCP.
- [x] `ctest -R mcptest` green with `src/mcp/` integrated.
- [x] `tests/mcp/` harness green (10/10) against the real `kdenlive --mcp` (offscreen); MCP Inspector CLI also listed and called `app_status` successfully.
- [x] `-DBUILD_MCP=OFF` configures cleanly with no MCP sources or `mcptest` in the build graph (full OFF build not run).
