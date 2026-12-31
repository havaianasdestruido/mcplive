# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Framework de applets MCP sem IA (Fase 22 do mcplive).

Um applet é só dados + duas funções:

- ``params``: lista ordenada de :class:`Param`. A UI (GUI ou CLI) apresenta
  **um parâmetro por vez, no topo da tela**, com Voltar/Continuar.
- ``build_plan(values) -> Plan``: calcula o que vai acontecer, sem efeito
  colateral. É o que a **tela de confirmação final** mostra.
- ``execute(values, plan, ctx) -> dict``: só roda depois da confirmação.

Nada aqui chama modelo de IA: applets são determinísticos (ffmpeg, MCP,
arquivos). A máquina de estados (:class:`WizardSession`) é headless e
testável; GUI (tkinter) e CLI são cascas finas sobre ela.
"""
from __future__ import annotations

import math
import os
from dataclasses import dataclass, field
from typing import Any, Callable, Optional

KINDS = ("file", "save_file", "float", "int", "choice", "bool", "text")


class ValidationError(ValueError):
    """Valor inválido para um parâmetro (mensagem pronta para o usuário)."""


@dataclass
class Param:
    name: str
    label: str
    kind: str = "text"
    default: Any = None
    help: str = ""
    unit: str = ""
    minimum: Optional[float] = None
    maximum: Optional[float] = None
    choices: tuple = ()          # para kind="choice": valores aceitos
    choice_labels: dict = field(default_factory=dict)
    filetypes: tuple = ()        # (("Áudio/vídeo", "*.wav *.mp4"), ...)
    required: bool = True

    def __post_init__(self):
        if self.kind not in KINDS:
            raise ValueError(f"kind inválido: {self.kind!r} (use um de {KINDS})")
        if self.kind == "choice" and not self.choices:
            raise ValueError(f"parâmetro {self.name}: choice exige choices")

    def coerce(self, raw: Any) -> Any:
        """Converte/valida um valor bruto (string da UI ou já tipado)."""
        if raw is None or (isinstance(raw, str) and raw.strip() == ""):
            if self.required:
                raise ValidationError(f"{self.label}: valor obrigatório.")
            return None if self.default is None else self.default
        try:
            if self.kind == "float":
                value = float(str(raw).replace(",", "."))
                if not math.isfinite(value):
                    raise ValidationError(f"{self.label}: valor não finito: {raw!r}.")
            elif self.kind == "int":
                fvalue = float(str(raw).replace(",", "."))
                if not math.isfinite(fvalue) or abs(fvalue) > 2**53:
                    raise ValidationError(f"{self.label}: inteiro fora do intervalo seguro: {raw!r}.")
                value = int(fvalue)
            elif self.kind == "bool":
                if isinstance(raw, bool):
                    value = raw
                else:
                    token = str(raw).strip().lower()
                    if token in ("1", "s", "sim", "y", "yes", "true"):
                        value = True
                    elif token in ("0", "n", "nao", "não", "no", "false"):
                        value = False
                    else:
                        raise ValidationError(f"{self.label}: sim/não inválido: {raw!r}.")
            elif self.kind == "choice":
                value = raw if raw in self.choices else str(raw).strip()
                if value not in self.choices:
                    raise ValidationError(
                        f"{self.label}: escolha uma de {', '.join(map(str, self.choices))}.")
            elif self.kind in ("file", "save_file"):
                value = os.path.expanduser(str(raw).strip())
                if self.kind == "file" and not os.path.isfile(value):
                    raise ValidationError(f"{self.label}: arquivo não encontrado: {value}")
            else:
                value = str(raw).strip()
        except ValidationError:
            raise
        except (TypeError, ValueError, OverflowError):
            raise ValidationError(f"{self.label}: valor inválido: {raw!r}.") from None
        if self.kind in ("float", "int"):
            if self.minimum is not None and value < self.minimum:
                raise ValidationError(
                    f"{self.label}: mínimo é {self.minimum:g}{self.unit} (veio {value:g}).")
            if self.maximum is not None and value > self.maximum:
                raise ValidationError(
                    f"{self.label}: máximo é {self.maximum:g}{self.unit} (veio {value:g}).")
        return value

    def display(self, value: Any) -> str:
        if value is None:
            return "(vazio)"
        if self.kind == "bool":
            return "sim" if value else "não"
        if self.kind == "choice":
            return self.choice_labels.get(value, str(value))
        if isinstance(value, float):
            return f"{value:g}{self.unit}"
        return f"{value}{self.unit}"


@dataclass
class Plan:
    """O que a tela de confirmação mostra; ``data`` é o payload executável."""
    summary: list          # linhas legíveis (pt-BR)
    data: dict = field(default_factory=dict)


@dataclass
class Context:
    """Serviços que o execute pode usar (injetáveis em teste)."""
    mcp_client: Any = None        # McpStdioClient já conectado, ou None
    mcp_command: Optional[str] = None
    log: Callable[[str], None] = print


@dataclass
class Applet:
    id: str
    title: str
    description: str
    params: list
    build_plan: Callable[[dict], Plan]
    execute: Callable[[dict, Plan, Context], dict]
    # Hook opcional: chamado após um valor ser aceito; pode ajustar os
    # valores seguintes (ex.: preset preenche limiar/tolerância/respiro).
    on_value_change: Optional[Callable[[dict, str], None]] = None

    def defaults(self) -> dict:
        return {p.name: p.default for p in self.params}

    def param(self, name: str) -> Param:
        for p in self.params:
            if p.name == name:
                return p
        raise KeyError(name)


class WizardSession:
    """Estado do assistente: um parâmetro por vez, confirmação no fim.

    ``index`` vai de 0..len(params); ``index == len(params)`` é a tela de
    confirmação final. Nada executa sem passar por :meth:`confirm`.
    """

    def __init__(self, applet: Applet, initial: Optional[dict] = None):
        self.applet = applet
        self.values = applet.defaults()
        if initial:
            for name, raw in initial.items():
                self.values[name] = applet.param(name).coerce(raw)
        self.index = 0
        self.plan: Optional[Plan] = None
        self.cancelled = False

    @property
    def total(self) -> int:
        return len(self.applet.params)

    @property
    def at_confirmation(self) -> bool:
        return self.index >= self.total

    def current(self) -> Optional[Param]:
        return None if self.at_confirmation else self.applet.params[self.index]

    def set_current(self, raw: Any) -> Any:
        """Valida o parâmetro atual, guarda e avança um passo."""
        param = self.current()
        if param is None:
            raise ValidationError("já estamos na tela de confirmação.")
        value = param.coerce(raw)
        self.values[param.name] = value
        if self.applet.on_value_change:
            self.applet.on_value_change(self.values, param.name)
        self.index += 1
        if self.at_confirmation:
            try:
                self.plan = self.applet.build_plan(dict(self.values))
            except Exception:
                self.index -= 1  # fica no último parâmetro para corrigir
                raise
        return value

    def back(self) -> bool:
        """Volta um passo (da confirmação volta ao último parâmetro)."""
        if self.index == 0:
            return False
        self.index -= 1
        self.plan = None
        return True

    def cancel(self) -> None:
        self.cancelled = True

    def confirmation_lines(self) -> list:
        if not self.at_confirmation or self.plan is None:
            raise ValidationError("confirmação só depois do último parâmetro.")
        lines = [f"{p.label}: {p.display(self.values.get(p.name))}"
                 for p in self.applet.params]
        lines.append("")
        lines.extend(self.plan.summary)
        return lines

    def confirm(self, ctx: Optional[Context] = None) -> dict:
        if self.cancelled:
            raise ValidationError("assistente cancelado.")
        if not self.at_confirmation or self.plan is None:
            raise ValidationError("confirme só na tela de confirmação final.")
        return self.applet.execute(dict(self.values), self.plan, ctx or Context())
