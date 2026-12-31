# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Entrada: GUI por padrão, mesmo assistente no terminal com ``--cli``.

    python3 -m mcplive_applets list
    python3 -m mcplive_applets run cortar-silencio
    python3 -m mcplive_applets run cortar-silencio --cli \
        --set arquivo=video.mp4 --set preset=agressivo --yes
    python3 -m mcplive_applets run cortar-silencio --mcp-cmd 'kdenlive --mcp'
"""
from __future__ import annotations

import argparse
import json
import os
import sys

try:
    from . import registry
    from .framework import Context, ValidationError, WizardSession
except ImportError:  # executado como script solto (python3 .../cli.py)
    import os as _os
    sys.path.insert(0, _os.path.dirname(_os.path.dirname(_os.path.abspath(__file__))))
    from mcplive_applets import registry
    from mcplive_applets.framework import Context, ValidationError, WizardSession


def _run_cli(applet, ctx, initial, assume_yes, input_fn=input, out=print):
    """Um parâmetro por vez no terminal; confirmação final antes de executar."""
    session = WizardSession(applet, initial=initial)
    while not session.at_confirmation:
        param = session.current()
        out(f"\n[{session.index + 1}/{session.total}] {param.label}")
        if param.help:
            out(f"  {param.help}")
        if param.kind == "choice":
            for i, choice in enumerate(param.choices, 1):
                out(f"  {i}) {param.choice_labels.get(choice, choice)}")
        current = session.values.get(param.name)
        hint = f" [{param.display(current)}]" if current not in (None, "") else ""
        raw = input_fn(f"> {param.name}{hint}: ").strip()
        if raw.lower() in ("q", "cancelar"):
            out("Cancelado; nada foi executado.")
            return None
        if raw == "" and current is not None:
            raw = current
        elif param.kind == "choice" and raw.isdigit() and \
                1 <= int(raw) <= len(param.choices):
            raw = param.choices[int(raw) - 1]
        try:
            session.set_current(raw)
        except Exception as exc:  # validação ou plano: fica no parâmetro
            out(f"  {exc}")
    out("\n=== Confirmação final ===")
    out("\n".join(session.confirmation_lines()))
    if not assume_yes:
        answer = input_fn("\nExecutar? [s/N]: ").strip().lower()
        if answer not in ("s", "sim", "y", "yes"):
            out("Cancelado na confirmação; nada foi executado.")
            return None
    result = session.confirm(ctx)
    out(json.dumps(result, ensure_ascii=False, indent=2, default=str))
    return result


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(prog="mcplive-applets", description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="lista os applets disponíveis")
    run = sub.add_parser("run", help="abre o assistente de um applet")
    run.add_argument("applet")
    run.add_argument("--cli", action="store_true",
                     help="assistente no terminal em vez da GUI")
    run.add_argument("--set", action="append", default=[], metavar="NOME=VALOR",
                     help="pré-preenche um parâmetro (pode repetir)")
    run.add_argument("--yes", action="store_true",
                     help="no --cli, pula a pergunta da confirmação final")
    run.add_argument("--mcp-cmd", default=None,
                     help="comando do servidor MCP (ou MCPLIVE_MCP_CMD), "
                          "ex.: 'kdenlive --mcp'")
    args = parser.parse_args(argv)

    applets = registry()
    if args.cmd == "list":
        for applet in applets.values():
            print(f"{applet.id}\t{applet.title} — {applet.description}")
        return 0

    applet = applets.get(args.applet)
    if applet is None:
        print(f"applet desconhecido: {args.applet!r} "
              f"(disponíveis: {', '.join(applets)})", file=sys.stderr)
        return 2
    initial = {}
    for item in args.set:
        name, sep, value = item.partition("=")
        if not sep:
            print(f"--set espera NOME=VALOR, veio {item!r}", file=sys.stderr)
            return 2
        initial[name] = value
    ctx = Context(mcp_command=args.mcp_cmd)
    try:
        if args.cli:
            _run_cli(applet, ctx, initial, args.yes)
        else:
            try:
                from .gui import run_gui
            except ImportError:
                from mcplive_applets.gui import run_gui
            run_gui(applet, ctx=ctx, initial=initial or None)
    except (ValidationError, KeyError) as exc:
        print(f"erro: {exc}", file=sys.stderr)
        return 2
    except Exception as exc:
        print(f"erro: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
