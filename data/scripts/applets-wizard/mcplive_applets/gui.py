# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""GUI tkinter do assistente: parâmetro atual no topo, um por vez.

Layout fixo em todas as telas:

    ┌────────────────────────────────────────┐
    │ Título do applet        Passo 2 de 8   │  <- topo
    │ Rótulo do parâmetro (grande)           │
    │ ajuda curta                            │
    │ [ entrada / Procurar… / opções ]       │
    │ erro de validação (se houver)          │
    │ Cancelar            Voltar  Continuar  │
    └────────────────────────────────────────┘

A última tela é a confirmação final: resumo de todos os parâmetros + plano
calculado, com Voltar / Cancelar / Confirmar e executar. Nada executa
antes dela.
"""
from __future__ import annotations

import os
import sys

from . import filepicker
from .framework import Applet, Context, ValidationError, WizardSession


class WizardWindow:
    def __init__(self, applet: Applet, ctx: Context = None, root=None,
                 initial: dict = None):
        import tkinter as tk
        self.tk = tk
        self.applet = applet
        self.ctx = ctx or Context()
        self.session = WizardSession(applet, initial=initial)
        self.result = None
        self.root = root or tk.Tk()
        self.root.title(f"mcplive — {applet.title}")
        self.root.minsize(520, 340)
        self._build_chrome()
        self._render()

    # -- estrutura -------------------------------------------------------
    def _build_chrome(self):
        tk = self.tk
        top = tk.Frame(self.root, padx=16, pady=12)
        top.pack(fill="x")
        self.step_label = tk.Label(top, anchor="e", fg="#666666")
        self.step_label.pack(side="right")
        tk.Label(top, text=self.applet.title, font=("", 13, "bold"),
                 anchor="w").pack(side="left")
        self.heading = tk.Label(self.root, font=("", 16, "bold"), anchor="w",
                                padx=16, wraplength=640, justify="left")
        self.heading.pack(fill="x")
        self.help_label = tk.Label(self.root, anchor="w", padx=16, fg="#444444",
                                   wraplength=640, justify="left")
        self.help_label.pack(fill="x", pady=(2, 10))
        self.body = tk.Frame(self.root, padx=16)
        self.body.pack(fill="both", expand=True)
        self.error_label = tk.Label(self.root, anchor="w", padx=16, fg="#b00020",
                                    wraplength=640, justify="left")
        self.error_label.pack(fill="x", pady=(6, 0))
        footer = tk.Frame(self.root, padx=16, pady=12)
        footer.pack(fill="x")
        tk.Button(footer, text="Cancelar", command=self._cancel).pack(side="left")
        self.primary = tk.Button(footer, text="Continuar", command=self._primary,
                                 default="active")
        self.primary.pack(side="right")
        self.back_btn = tk.Button(footer, text="Voltar", command=self._back)
        self.back_btn.pack(side="right", padx=(0, 8))
        self.root.bind("<Return>", lambda _e: self._primary())
        self.root.bind("<Escape>", lambda _e: self._cancel())

    def _clear_body(self):
        for child in self.body.winfo_children():
            child.destroy()
        self.error_label.config(text="")

    # -- telas -----------------------------------------------------------
    def _render(self):
        self._clear_body()
        if self.session.at_confirmation:
            self._render_confirmation()
        else:
            self._render_param()

    def _render_param(self):
        tk = self.tk
        param = self.session.current()
        self.step_label.config(
            text=f"Parâmetro {self.session.index + 1} de {self.session.total}")
        self.heading.config(text=param.label)
        self.help_label.config(text=param.help or self.applet.description)
        self.primary.config(text="Continuar")
        self.back_btn.config(state="normal" if self.session.index else "disabled")
        value = self.session.values.get(param.name)
        self.var = tk.StringVar(value="" if value is None else str(value))

        if param.kind == "choice":
            for choice in param.choices:
                tk.Radiobutton(
                    self.body, text=param.choice_labels.get(choice, str(choice)),
                    variable=self.var, value=str(choice), anchor="w",
                    font=("", 12)).pack(fill="x", pady=2)
        elif param.kind == "bool":
            self.bool_var = tk.BooleanVar(value=bool(value))
            tk.Checkbutton(self.body, text=param.label, variable=self.bool_var,
                           font=("", 12)).pack(anchor="w")
        elif param.kind in ("file", "save_file"):
            row = tk.Frame(self.body)
            row.pack(fill="x")
            entry = tk.Entry(row, textvariable=self.var, font=("", 12))
            entry.pack(side="left", fill="x", expand=True)
            entry.focus_set()
            tk.Button(row, text="Procurar…",
                      command=lambda: self._browse(param)).pack(side="left", padx=(8, 0))
        else:
            entry = tk.Entry(self.body, textvariable=self.var, font=("", 14))
            entry.pack(fill="x")
            entry.focus_set()
            entry.select_range(0, "end")
            if param.unit:
                tk.Label(self.body, text=f"unidade: {param.unit}",
                         fg="#666666").pack(anchor="w", pady=(4, 0))

    def _browse(self, param):
        picker = (filepicker.pick_save_file if param.kind == "save_file"
                  else filepicker.pick_file)
        initialdir = None
        current = self.var.get().strip()
        if current:
            initialdir = os.path.dirname(os.path.expanduser(current)) or None
        path = picker(title=param.label, filetypes=param.filetypes,
                      initialdir=initialdir)
        if path:
            self.var.set(path)

    def _render_confirmation(self):
        tk = self.tk
        self.step_label.config(text="Confirmação final")
        self.heading.config(text="Confirmar antes de executar")
        self.help_label.config(
            text="Confira os parâmetros e o plano. Nada foi executado ainda.")
        self.primary.config(text="Confirmar e executar")
        self.back_btn.config(state="normal")
        text = tk.Text(self.body, height=14, wrap="word", font=("", 11))
        text.insert("1.0", "\n".join(self.session.confirmation_lines()))
        text.config(state="disabled")
        text.pack(fill="both", expand=True)

    def _render_result(self, lines):
        tk = self.tk
        self._clear_body()
        self.step_label.config(text="Concluído")
        self.heading.config(text="Pronto")
        self.help_label.config(text="")
        self.primary.config(text="Fechar")
        self.back_btn.config(state="disabled")
        text = tk.Text(self.body, height=14, wrap="word", font=("", 11))
        text.insert("1.0", "\n".join(lines))
        text.config(state="disabled")
        text.pack(fill="both", expand=True)
        self._done = True

    # -- ações -----------------------------------------------------------
    def _current_raw(self):
        param = self.session.current()
        if param is not None and param.kind == "bool":
            return self.bool_var.get()
        return self.var.get()

    def _primary(self):
        if getattr(self, "_done", False):
            self.root.destroy()
            return
        try:
            if self.session.at_confirmation:
                self.result = self.session.confirm(self.ctx)
                lines = [f"{k}: {v}" for k, v in self.result.items()]
                self._render_result(lines)
            else:
                self.session.set_current(self._current_raw())
                self._render()
        except ValidationError as exc:
            self.error_label.config(text=str(exc))
        except Exception as exc:  # plano/execute: mostra sem derrubar a janela
            self.error_label.config(text=f"Erro: {exc}")

    def _back(self):
        if self.session.back():
            self._render()

    def _cancel(self):
        self.session.cancel()
        self.result = None
        self.root.destroy()


def run_gui(applet: Applet, ctx: Context = None, initial: dict = None):
    if sys.platform.startswith("linux") and not (
            os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        raise RuntimeError(
            "sem DISPLAY/WAYLAND_DISPLAY: a GUI não abre aqui. "
            "Use o modo --cli (mesmo assistente no terminal).")
    window = WizardWindow(applet, ctx=ctx, initial=initial)
    window.root.mainloop()
    return window.result
