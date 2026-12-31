# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Seletor de arquivo nativo, por plataforma, sem dependência nova.

- **Windows**: ``tkinter.filedialog`` abre o diálogo comum do Win32.
- **macOS**: ``tkinter.filedialog`` abre o painel nativo do sistema.
- **Linux**: tkinter mostraria o diálogo do próprio Tk (não é GTK nem Qt),
  então preferimos a ferramenta do desktop quando ela existe:
  ``kdialog`` (Qt/KDE) ou ``zenity`` (GTK/GNOME), escolhida pelo
  ``XDG_CURRENT_DESKTOP``; sem nenhuma das duas, cai para o tkinter.

Retorna o caminho escolhido ou ``None`` se o usuário cancelar.
``runner``/``tk_factory`` são injetáveis para teste headless.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
from typing import Callable, Optional


def choose_backend(platform: str = None, env: dict = None,
                   which: Callable[[str], Optional[str]] = shutil.which) -> str:
    """'tkinter' | 'zenity' | 'kdialog' — decisão pura, testável."""
    platform = platform or sys.platform
    env = os.environ if env is None else env
    if platform.startswith("win") or platform == "darwin":
        return "tkinter"  # Win32 / painel macOS por baixo do filedialog
    desktop = (env.get("XDG_CURRENT_DESKTOP") or "").lower()
    order = ("kdialog", "zenity") if "kde" in desktop else ("zenity", "kdialog")
    for tool in order:
        if which(tool):
            return tool
    return "tkinter"


def _patterns(filetypes) -> list:
    pats = []
    for _label, pattern in filetypes or ():
        pats.extend(pattern.split())
    return pats


def _via_tool(tool, title, filetypes, initialdir, save, runner):
    if tool == "zenity":
        cmd = ["zenity", "--file-selection", f"--title={title}"]
        if save:
            cmd += ["--save", "--confirm-overwrite"]
        pats = _patterns(filetypes)
        if pats:
            cmd.append("--file-filter=" + " ".join(pats))
        if initialdir:
            cmd.append(f"--filename={initialdir.rstrip('/')}/")
    else:  # kdialog
        cmd = ["kdialog", "--title", title,
               "--getsavefilename" if save else "--getopenfilename",
               initialdir or os.path.expanduser("~")]
        pats = _patterns(filetypes)
        if pats:
            cmd.append(" ".join(pats))
    proc = runner(cmd, capture_output=True, text=True)
    path = (proc.stdout or "").strip()
    return path or None  # código != 0 / vazio = cancelou


def _via_tkinter(title, filetypes, initialdir, save, tk_factory):
    if tk_factory is None:
        import tkinter
        from tkinter import filedialog
        root = tkinter.Tk()
        root.withdraw()
        try:
            fn = filedialog.asksaveasfilename if save else filedialog.askopenfilename
            path = fn(title=title, filetypes=list(filetypes or ()),
                      initialdir=initialdir or None, parent=root)
        finally:
            root.destroy()
        return path or None
    return tk_factory(title=title, filetypes=filetypes,
                      initialdir=initialdir, save=save) or None


def pick_file(title="Escolher arquivo", filetypes=(), initialdir=None,
              backend="auto", runner=subprocess.run, tk_factory=None) -> Optional[str]:
    return _pick(title, filetypes, initialdir, False, backend, runner, tk_factory)


def pick_save_file(title="Salvar como", filetypes=(), initialdir=None,
                   backend="auto", runner=subprocess.run, tk_factory=None) -> Optional[str]:
    return _pick(title, filetypes, initialdir, True, backend, runner, tk_factory)


def _pick(title, filetypes, initialdir, save, backend, runner, tk_factory):
    if backend == "auto":
        backend = choose_backend()
    if backend in ("zenity", "kdialog"):
        return _via_tool(backend, title, filetypes, initialdir, save, runner)
    return _via_tkinter(title, filetypes, initialdir, save, tk_factory)
