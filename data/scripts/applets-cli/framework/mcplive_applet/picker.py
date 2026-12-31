"""Optional native file picker, with no third-party dependencies.

Order per platform: zenity -> kdialog -> tkinter (Linux), osascript (macOS),
PowerShell WinForms (Windows), tkinter as last resort anywhere.
Set ``MCPLIVE_PICKER=none`` to disable (headless/CI), or to a backend name
(``zenity``, ``kdialog``, ``osascript``, ``powershell``, ``tkinter``) to force it.

Returns ``None`` when the user cancels; raises :class:`AppletError`
(exit 4) when no picker can run at all, so callers never hang waiting.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

from .errors import AppletError, ExitCode


def _unavailable(why: str) -> AppletError:
    return AppletError(
        "picker_unavailable", f"native file picker unavailable: {why}",
        ExitCode.UNAVAILABLE,
        hint="pass the file path as an argument instead of using the picker")


def _run(cmd: list[str], cancel_codes: tuple[int, ...] = (1,)) -> str | None:
    """Run a picker command; stdout path, or None on user cancel.

    Only the documented cancel exit codes mean "cancelled"; any other
    failure (crash, bad DISPLAY, missing helper) is picker_unavailable so
    the caller can fall through to the next backend instead of reporting
    a cancellation that never happened.
    """
    try:
        p = subprocess.run(cmd, capture_output=True, text=True,
                           errors="replace", timeout=600)
    except (OSError, ValueError, subprocess.TimeoutExpired) as e:
        raise _unavailable(str(e)) from e
    out = p.stdout.strip()
    if p.returncode == 0:
        return out or None
    if p.returncode in cancel_codes:
        return None
    tail = p.stderr.strip().splitlines()
    raise _unavailable(f"{cmd[0]} exited {p.returncode}"
                       + (f": {tail[-1]}" if tail else ""))


def _zenity(title: str, save: bool, initial: str | None) -> str | None:
    cmd = ["zenity", "--file-selection", f"--title={title}"]
    if save:
        cmd.append("--save")
    if initial:
        cmd.append(f"--filename={initial}")
    return _run(cmd)


def _kdialog(title: str, save: bool, initial: str | None) -> str | None:
    cmd = ["kdialog", "--title", title,
           "--getsavefilename" if save else "--getopenfilename",
           initial or "."]
    return _run(cmd)


def _osascript(title: str, save: bool, initial: str | None) -> str | None:
    verb = "choose file name" if save else "choose file"
    safe_title = title.replace("\\", "\\\\").replace('"', '\\"')
    script = (f'POSIX path of ({verb} with prompt "{safe_title}")')
    return _run(["osascript", "-e", script])


def _powershell(title: str, save: bool, initial: str | None) -> str | None:
    cls = "SaveFileDialog" if save else "OpenFileDialog"
    ps = (f"Add-Type -AssemblyName System.Windows.Forms; "
          f"$d = New-Object System.Windows.Forms.{cls}; "
          f"$d.Title = '{title.replace(chr(39), chr(39) * 2)}'; "
          f"if ($d.ShowDialog() -eq 'OK') {{ $d.FileName }}")
    return _run(["powershell", "-NoProfile", "-Command", ps])


def _tkinter(title: str, save: bool, initial: str | None) -> str | None:
    try:
        import tkinter
        from tkinter import filedialog
    except Exception as e:  # no Tk installed / no display
        raise _unavailable(f"tkinter: {e}") from e
    try:
        root = tkinter.Tk()
    except Exception as e:  # bogus DISPLAY, no Tk runtime, ...
        raise _unavailable(f"tkinter: {e}") from e
    root.withdraw()
    try:
        fn = filedialog.asksaveasfilename if save else filedialog.askopenfilename
        return fn(title=title, initialdir=initial or None) or None
    except Exception as e:
        raise _unavailable(f"tkinter: {e}") from e
    finally:
        try:
            root.destroy()
        except Exception:
            pass


_BACKENDS = {"zenity": _zenity, "kdialog": _kdialog, "osascript": _osascript,
             "powershell": _powershell, "tkinter": _tkinter}
_BINARIES = {"zenity": "zenity", "kdialog": "kdialog", "osascript": "osascript",
             "powershell": "powershell"}


def pick_file(title: str = "Choose a file", *, save: bool = False,
              initial_dir: str | Path | None = None) -> Path | None:
    """Open the native picker. None = user cancelled."""
    forced = os.environ.get("MCPLIVE_PICKER", "").strip().lower()
    if forced == "none":
        raise _unavailable("disabled via MCPLIVE_PICKER=none")
    if forced and forced not in _BACKENDS:
        raise _unavailable(f"unknown MCPLIVE_PICKER={forced!r}")
    if sys.platform.startswith("linux") and not (
            os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        raise _unavailable("no DISPLAY/WAYLAND_DISPLAY (headless session)")

    if forced:
        order = [forced]
    elif sys.platform == "darwin":
        order = ["osascript", "tkinter"]
    elif sys.platform.startswith("win"):
        order = ["powershell", "tkinter"]
    else:
        order = ["zenity", "kdialog", "tkinter"]

    initial = str(initial_dir) if initial_dir else None
    last: AppletError | None = None
    for name in order:
        binary = _BINARIES.get(name)
        if binary and not shutil.which(binary):
            last = _unavailable(f"{binary} not installed")
            continue
        try:
            picked = _BACKENDS[name](title, save, initial)
        except AppletError as e:
            last = e
            continue
        return Path(picked).expanduser() if picked else None
    raise last or _unavailable("no backend tried")
