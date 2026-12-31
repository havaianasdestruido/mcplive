# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Applets MCP sem IA do mcplive (Fase 22)."""
from .framework import Applet, Context, Param, Plan, ValidationError, WizardSession
from .silence import make_applet as _silence_applet

__version__ = "0.1.0"


def registry() -> dict:
    """id -> Applet. Novos applets entram aqui (um módulo por applet)."""
    applets = [_silence_applet()]
    return {a.id: a for a in applets}
