#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2024 Jean-Baptiste Mardelle <jb@kdenlive.org>
# SPDX-FileCopyrightText: 2022 Julius Künzel <julius.kuenzel@kde.org>
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import sys
import os
import subprocess
import importlib.metadata
import importlib.util
from pathlib import Path


def pip_tmp_folder():
    # Respect the platform cache dir instead of hardcoding ~/.cache
    # (wrong on macOS, and ignores XDG_CACHE_HOME on Linux).
    xdg = os.environ.get("XDG_CACHE_HOME")
    if xdg:
        base = Path(xdg)
    elif sys.platform == "darwin":
        base = Path.home() / "Library" / "Caches"
    elif sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA", Path.home())) / "cache"
    else:
        base = Path.home() / ".cache"
    return str(base / "pip-kdenlive-tmp-folder")


def print_help():
    print("""
    THIS SCRIPT IS PART OF KDENLIVE (www.kdenlive.org)

    Usage: python3 checkpackages.py [mode] [packages]

    Where [packages] is a list of python package names separated by blank space

    And [mode] one of the following:

    --help     print this help
    --install  install missing packages
    --upgrade  upgrade the packages
    --details  show details about the packages like eg. version
    --check    show which of the given packages are not yet installed
    """)


if '--help' in sys.argv:
    print_help()
    sys.exit()

required = set()
missing = set()

for arg in sys.argv[1:]:
    if arg.startswith("-") and not arg.startswith("--"):
        # "-ihttps://evil/simple" etc. would reach pip as an option.
        sys.exit(f"Error: invalid package name: {arg}")
    if not arg.startswith("--"):
        if arg.endswith(".txt"):
            required.add(arg)
        else:
            required.add(arg.lower().replace("_", "-"))

if len(required) == 0:
    print_help()
    sys.exit("Error: You need to provide at least one package name")

installed = {pkg.metadata['Name'] for pkg in importlib.metadata.distributions()}
normalizedInstalled = set()
for i in installed:
    if i is None:
        continue
    normalizedInstalled.add(i.lower().replace("_", "-"))

missing = {r for r in required - normalizedInstalled if not r.endswith(".txt")}
# A requirements file still triggers --install/-upgrade of its contents.
if any(r.endswith(".txt") for r in required):
    missing |= {r for r in required if r.endswith(".txt")}
failures = []

if '--check' in sys.argv:
    for m in sorted(m for m in missing if not m.endswith(".txt")):
        print("Missing: ", m)
elif '--install' in sys.argv and len(sys.argv) > 1:
    # install missing modules
    python = sys.executable
    if len(missing) > 0:
        print("Installing missing packages: ", missing)
        tmpFolder = pip_tmp_folder()
        print("Using tmp folder: ", tmpFolder)
        os.makedirs(tmpFolder, exist_ok=True)
        my_env = os.environ.copy()
        my_env["TMPDIR"] = tmpFolder
        my_env["TMP"] = tmpFolder
        my_env["TEMP"] = tmpFolder
        for m in missing:
            try:
                if m.endswith(".txt"):
                    subprocess.check_call([python, '-m', 'pip', 'install', '-r', m, '--no-cache-dir'], env=my_env)
                else:
                    subprocess.check_call([python, '-m', 'pip', 'install', m, '--no-cache-dir'], env=my_env)
            except Exception as exc:
                print("failed installing ", m, exc, file=sys.stderr)
                failures.append(m)
elif '--force-install' in sys.argv and len(sys.argv) > 1:
    # install missing modules
    python = sys.executable
    if len(missing) > 0:
        print("Installing missing packages: ", missing)
        tmpFolder = pip_tmp_folder()
        print("Using tmp folder: ", tmpFolder)
        os.makedirs(tmpFolder, exist_ok=True)
        my_env = os.environ.copy()
        my_env["TMPDIR"] = tmpFolder
        my_env["TMP"] = tmpFolder
        my_env["TEMP"] = tmpFolder
        for m in missing:
            try:
                if m.endswith(".txt"):
                    subprocess.check_call([python, '-m', 'pip', 'install', '--force-reinstall', '-r', m, '--no-cache-dir'], env=my_env)
                else:
                    subprocess.check_call([python, '-m', 'pip', 'install', '--force-reinstall', m, '--no-cache-dir'], env=my_env)
            except Exception as exc:
                print("failed installing ", m, exc, file=sys.stderr)
                failures.append(m)
elif '--upgrade' in sys.argv:
    # update modules
    # print("Updating packages: ", required)
    python = sys.executable
    for r in sorted(required):  # only declared packages, never everything installed
        try:
            if r.endswith(".txt"):
                subprocess.check_call([python, '-m', 'pip', 'install', '--upgrade', '-r', r])
            else:
                subprocess.check_call([python, '-m', 'pip', 'install', '--upgrade', r])
        except Exception as exc:
            print("failed upgrading ", r, exc, file=sys.stderr)
            failures.append(r)
elif '--details' in sys.argv:
    # check modules version
    python = sys.executable
    for m in sorted(m for m in missing if not m.endswith(".txt")):
        print(m, "==missing", file=sys.stdout,flush=True)
    subprocess.check_call([python, '-m', 'pip', 'freeze'])
else:
    print_help()
    sys.exit("Error: You need to provide a mode")

if failures:
    print("FAILED:", ", ".join(sorted(failures)), file=sys.stderr)
    sys.exit(1)
