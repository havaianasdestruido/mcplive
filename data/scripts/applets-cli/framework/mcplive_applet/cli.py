"""Applet CLI framework: one declaration -> excellent --help, predictable I/O.

An applet declares its parameters once (:class:`Param` list) and a handler.
The framework adds the common flags every applet shares, resolves the backend
(MCP stdio vs direct ffmpeg), confirms parameters with a human when there is
a terminal, and emits either human text or a single JSON envelope.

Contract (same for every applet, documented in --help):
  * stdout carries ONLY the result (human text, or one JSON object with --json)
  * progress/logs/errors go to stderr
  * --json never prompts; confirmation happens only on a TTY (or --confirm)
  * exit codes are the documented table in errors.EXIT_CODE_HELP
  * --mode auto (default): MCP if --mcp-command/$MCPLIVE_MCP_COMMAND is set,
    otherwise direct ffmpeg -- so a weak agent with no MCP support just runs
    the applet with plain arguments and gets the job done.
  * flag abbreviations are NOT accepted (--jso is a usage error, not --json):
    the accepted spelling is exactly what --help prints.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable

from .errors import EXIT_CODE_HELP, AppletError, ExitCode
from .mcp_client import McpStdioClient
from .picker import pick_file

PARAM_TYPES = ("string", "integer", "number", "boolean", "file-in",
               "file-out", "directory", "time")

# Names the framework itself owns; an applet Param may not reuse them.
RESERVED_PARAM_NAMES = frozenset({
    "help", "mode", "mcp_command", "mcp_timeout", "ffmpeg", "ffprobe",
    "overwrite", "pick_input", "yes", "confirm", "dry_run", "json",
    "quiet", "version",
})

_PARAM_NAME_RE = re.compile(r"^[a-z][a-z0-9_]*$")
_APPLET_NAME_RE = re.compile(r"^[a-z0-9][a-z0-9_-]*$")
# Strict numerics: float()/int() would also accept 'nan', 'inf', '1_0',
# surrounding whitespace and (for float) '1e999' -> inf. None of those are
# documented applet input, and nan silently defeats min/max checks.
_TIME_RE = re.compile(r"^(?:\d+(?:\.\d+)?|\.\d+)"
                      r"(?::(?:\d+(?:\.\d+)?|\.\d+)){0,2}$")
_INTEGER_RE = re.compile(r"^[+-]?\d+$")
_NUMBER_RE = re.compile(r"^[+-]?(?:\d+(?:\.\d+)?|\.\d+)(?:[eE][+-]?\d+)?$")


def parse_time(value: str) -> float:
    """Seconds as '90', '1:30' or '00:01:30.5' -> float seconds.

    Strict: no sign, no nan/inf, no empty components, finite result.
    Components above 59 are accepted leniently ('1:90' == 150s).
    """
    if not isinstance(value, str) or not _TIME_RE.match(value):
        raise argparse.ArgumentTypeError(
            f"invalid time {value!r}: use seconds (90), MM:SS (1:30) "
            f"or HH:MM:SS (00:01:30)")
    seconds = 0.0
    for part in value.split(":"):
        seconds = seconds * 60 + float(part)
    if not math.isfinite(seconds):
        raise argparse.ArgumentTypeError(f"invalid time {value!r}: too large")
    return seconds


def parse_integer(value: str) -> int:
    """Strict integer: optional sign + digits (no '1_0', no whitespace)."""
    if not isinstance(value, str) or not _INTEGER_RE.match(value):
        raise argparse.ArgumentTypeError(f"invalid integer {value!r}")
    try:
        return int(value)
    except ValueError:  # absurd digit count (Python's int-max-str-digits)
        raise argparse.ArgumentTypeError(
            f"invalid integer {value!r}: too many digits") from None


def parse_number(value: str) -> float:
    """Strict finite number: no nan/inf, no underscores, no overflow to inf."""
    if not isinstance(value, str) or not _NUMBER_RE.match(value):
        raise argparse.ArgumentTypeError(f"invalid number {value!r}")
    number = float(value)
    if not math.isfinite(number):
        raise argparse.ArgumentTypeError(f"invalid number {value!r}: too large")
    return number


def _parse_timeout(value: str) -> float:
    number = parse_number(value)
    if number <= 0:
        raise argparse.ArgumentTypeError(
            f"invalid timeout {value!r}: must be > 0 seconds")
    return number


def _is_real_number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) \
        and math.isfinite(float(value))


def _fmt_number(value: Any) -> str:
    # f"{value:g}" overflows on huge ints; str() never does.
    return str(value) if isinstance(value, int) else f"{value:g}"


@dataclass
class Param:
    """One applet parameter. ``name`` uses underscores; CLI flag is --kebab-case.

    Positional when ``positional=True`` (name shown as-is). ``type`` is one of
    PARAM_TYPES; ``choices`` makes it an enum; ``min``/``max`` bound numbers.
    Invalid declarations raise ValueError immediately (developer error),
    never an argparse traceback at first run.
    """
    name: str
    help: str
    type: str = "string"
    default: Any = None
    required: bool = False
    positional: bool = False
    choices: list | None = None
    min: float | None = None
    max: float | None = None
    metavar: str | None = None

    def __post_init__(self):
        if not isinstance(self.name, str) or not _PARAM_NAME_RE.match(self.name):
            raise ValueError(f"Param name {self.name!r}: use lowercase "
                             f"snake_case starting with a letter")
        if self.name in RESERVED_PARAM_NAMES:
            raise ValueError(f"Param {self.name}: name is reserved by the "
                             f"framework common options")
        if not isinstance(self.help, str) or not self.help.strip():
            raise ValueError(f"Param {self.name}: help must be non-empty text")
        if self.type not in PARAM_TYPES:
            raise ValueError(f"Param {self.name}: unknown type {self.type!r}, "
                             f"use one of {PARAM_TYPES}")
        if self.required and self.default is not None:
            raise ValueError(f"Param {self.name}: required + default is contradictory")
        if self.type == "boolean":
            if self.positional:
                raise ValueError(f"Param {self.name}: boolean params are flags, "
                                 f"they cannot be positional")
            if self.required:
                raise ValueError(f"Param {self.name}: boolean flags cannot be "
                                 f"required (absence already means False)")
            if self.choices or self.min is not None or self.max is not None:
                raise ValueError(f"Param {self.name}: boolean params take no "
                                 f"choices/min/max")
            if self.default is not None and not isinstance(self.default, bool):
                raise ValueError(f"Param {self.name}: boolean default must be bool")
        if (self.min is not None or self.max is not None) and \
                self.type not in ("integer", "number", "time"):
            raise ValueError(f"Param {self.name}: min/max only bound "
                             f"integer/number/time params")
        for bound in (self.min, self.max):
            if bound is not None and not _is_real_number(bound):
                raise ValueError(f"Param {self.name}: min/max must be finite numbers")
        if self.min is not None and self.max is not None and self.min > self.max:
            raise ValueError(f"Param {self.name}: min ({self.min}) > max ({self.max})")
        if self.choices is not None:
            if not isinstance(self.choices, (list, tuple)) or not self.choices:
                raise ValueError(f"Param {self.name}: choices must be a non-empty list")
            self.choices = list(self.choices)
            for choice in self.choices:
                if not self._value_type_ok(choice):
                    raise ValueError(f"Param {self.name}: choice {choice!r} does "
                                     f"not match type {self.type!r}")
        if self.default is not None:
            if not self._value_type_ok(self.default):
                raise ValueError(f"Param {self.name}: default {self.default!r} does "
                                 f"not match type {self.type!r}")
            if self.choices and self.default not in self.choices:
                raise ValueError(f"Param {self.name}: default {self.default!r} "
                                 f"is not one of choices {self.choices!r}")
            if self.min is not None and self.default < self.min:
                raise ValueError(f"Param {self.name}: default below min")
            if self.max is not None and self.default > self.max:
                raise ValueError(f"Param {self.name}: default above max")
        if self.metavar is not None and \
                (not isinstance(self.metavar, str) or not self.metavar):
            raise ValueError(f"Param {self.name}: metavar must be non-empty text")

    def _value_type_ok(self, value: Any) -> bool:
        if self.type == "integer":
            return isinstance(value, int) and not isinstance(value, bool)
        if self.type in ("number", "time"):
            return _is_real_number(value)
        if self.type == "boolean":
            return isinstance(value, bool)
        return isinstance(value, str)


@dataclass
class AppletSpec:
    name: str                      # e.g. "trim-clip"
    description: str               # one paragraph, shown at top of --help
    params: list[Param]
    handler: Callable[["Context", argparse.Namespace], dict]
    version: str = "1.0.0"
    examples: list[str] = field(default_factory=list)  # full command lines
    supports_mcp: bool = True
    supports_ffmpeg: bool = True
    # Name of a file-in param that --pick-input can fill via native dialog.
    pickable_input: str | None = None

    def __post_init__(self):
        if not isinstance(self.name, str) or not _APPLET_NAME_RE.match(self.name):
            raise ValueError(f"applet name {self.name!r}: use lowercase "
                             f"letters/digits/'-'/'_'")
        if not isinstance(self.description, str) or not self.description.strip():
            raise ValueError(f"{self.name}: description must be non-empty text")
        if not isinstance(self.version, str) or not self.version:
            raise ValueError(f"{self.name}: version must be non-empty text")
        if not callable(self.handler):
            raise ValueError(f"{self.name}: handler must be callable")
        if not isinstance(self.params, (list, tuple)) or \
                not all(isinstance(p, Param) for p in self.params):
            raise ValueError(f"{self.name}: params must be a list of Param")
        self.params = list(self.params)
        names = [p.name for p in self.params]
        duplicates = sorted({n for n in names if names.count(n) > 1})
        if duplicates:
            raise ValueError(f"{self.name}: duplicate param names {duplicates}")
        if not self.supports_mcp and not self.supports_ffmpeg:
            raise ValueError(f"{self.name}: applet must support at least one "
                             f"backend (mcp and/or ffmpeg)")
        if not isinstance(self.examples, (list, tuple)) or \
                not all(isinstance(e, str) for e in self.examples):
            raise ValueError(f"{self.name}: examples must be a list of strings")
        self.examples = list(self.examples)
        if self.pickable_input is not None:
            match = [p for p in self.params if p.name == self.pickable_input]
            if not match:
                raise ValueError(f"{self.name}: pickable_input "
                                 f"{self.pickable_input!r} is not a param")
            if match[0].type != "file-in":
                raise ValueError(f"{self.name}: pickable_input "
                                 f"{self.pickable_input!r} must be type file-in")
            if match[0].required:
                raise ValueError(f"{self.name}: pickable_input "
                                 f"{self.pickable_input!r} cannot be required "
                                 f"(the picker must be able to fill it)")


@dataclass
class Context:
    spec: AppletSpec
    mode: str                      # resolved: "mcp" | "ffmpeg"
    args: argparse.Namespace
    _mcp: McpStdioClient | None = None

    def log(self, message: str) -> None:
        if not self.args.quiet:
            print(f"[{self.spec.name}] {message}", file=sys.stderr)

    @property
    def mcp(self) -> McpStdioClient:
        """Connected MCP client (started lazily, closed by the framework)."""
        if self.mode != "mcp":
            raise AppletError("mcp_not_selected",
                              "handler asked for MCP but mode is ffmpeg",
                              ExitCode.UNAVAILABLE)
        if self._mcp is None:
            self._mcp = McpStdioClient(
                self.args.mcp_command or "", timeout=self.args.mcp_timeout,
                client_name=f"mcplive-applet-{self.spec.name}",
                client_version=self.spec.version)
            self._mcp.start()
            info = self._mcp.server_info
            self.log(f"connected to MCP server "
                     f"{info.get('name', '?')} {info.get('version', '')}".rstrip())
        return self._mcp

    def close(self) -> None:
        if self._mcp is not None:
            try:
                self._mcp.close()
            except Exception:
                pass  # closing must never mask the applet's own result
            self._mcp = None


class _BrokenPipe(Exception):
    """stdout/stderr closed under us; nothing more can be emitted."""


def _scan_json_requested(argv: list[str]) -> bool:
    """True if --json appears before a '--' terminator.

    '--json=...' also counts: the user clearly asked for JSON, so the usage
    error about that very flag should still be a JSON envelope. A '--json'
    after '--' is a positional value (e.g. a filename), not the flag.
    """
    for token in argv:
        if token == "--":
            return False
        if token == "--json" or token.startswith("--json="):
            return True
    return False


def _resolve_mode_value(spec: AppletSpec, mode: str,
                        mcp_command: str | None) -> str:
    if mode == "mcp" and spec.supports_mcp:
        return "mcp"
    if mode == "ffmpeg" and spec.supports_ffmpeg:
        return "ffmpeg"
    # auto (or an unsupported explicit mode, which argparse will reject):
    if spec.supports_mcp and mcp_command and str(mcp_command).strip():
        return "mcp"
    if spec.supports_ffmpeg:
        return "ffmpeg"
    return "mcp"  # mcp-only applet: let the client raise the clear error


def _scan_error_mode(spec: AppletSpec, argv: list[str]) -> str:
    """Best-effort resolved mode for a usage-error envelope (pre-parse)."""
    mode = "auto"
    mcp_command = os.environ.get("MCPLIVE_MCP_COMMAND")
    i = 0
    while i < len(argv):
        token = argv[i]
        if token == "--":
            break
        if token == "--mode" and i + 1 < len(argv):
            mode = argv[i + 1]
            i += 1
        elif token.startswith("--mode="):
            mode = token.split("=", 1)[1]
        elif token == "--mcp-command" and i + 1 < len(argv):
            mcp_command = argv[i + 1]
            i += 1
        elif token.startswith("--mcp-command="):
            mcp_command = token.split("=", 1)[1]
        i += 1
    if mode not in ("auto", "mcp", "ffmpeg"):
        mode = "auto"
    return _resolve_mode_value(spec, mode, mcp_command)


class _VersionAction(argparse.Action):
    """--version that honours --json (fuzz a16): envelope, not plain text."""

    def __init__(self, option_strings, dest=argparse.SUPPRESS,
                 default=argparse.SUPPRESS, help=None):
        super().__init__(option_strings=option_strings, dest=dest,
                         default=default, nargs=0, help=help)

    def __call__(self, parser, namespace, values, option_string=None):
        if getattr(parser, "_json_requested", False):
            print(json.dumps(_envelope(
                getattr(parser, "_applet_name", "applet"),
                getattr(parser, "_applet_version", "?"), None, ok=True,
                result={"version": getattr(parser, "_applet_version", "?")},
                duration_ms=0), ensure_ascii=True, allow_nan=False))
        else:
            print(f"{getattr(parser, '_applet_name', 'applet')} "
                  f"{getattr(parser, '_applet_version', '?')}")
        raise SystemExit(0)


class _Parser(argparse.ArgumentParser):
    """Argparse that honours --json even for usage errors (exit 2)."""

    def print_help(self, file=None):
        if getattr(self, "_json_requested", False):
            print(json.dumps(_envelope(
                getattr(self, "_applet_name", "applet"),
                getattr(self, "_applet_version", "?"), None, ok=True,
                result={"help": self.format_help()}, duration_ms=0),
                ensure_ascii=True, allow_nan=False))
            return
        super().print_help(file)

    def error(self, message: str):  # noqa: D102 - argparse hook
        json_requested = getattr(self, "_json_requested", None)
        if json_requested is None:  # standalone parser: fall back to sys.argv
            json_requested = _scan_json_requested(sys.argv[1:])
        try:
            if json_requested:
                print(json.dumps(_envelope(
                    getattr(self, "_applet_name", "applet"),
                    getattr(self, "_applet_version", "?"),
                    getattr(self, "_error_mode", None), ok=False,
                    error=AppletError("usage_error", message, ExitCode.USAGE,
                                      hint="run with --help to see all parameters"),
                    duration_ms=0), ensure_ascii=True, allow_nan=False))
            else:
                self.print_usage(sys.stderr)
                print(f"{self.prog}: error: {message}", file=sys.stderr)
                print(f"hint: run '{self.prog} --help' to see all parameters",
                      file=sys.stderr)
        except BrokenPipeError:
            raise SystemExit(141) from None
        raise SystemExit(int(ExitCode.USAGE))


def _envelope(name: str, version: str, mode: str | None, *, ok: bool,
              result: dict | None = None, error: AppletError | None = None,
              duration_ms: int) -> dict:
    return {"ok": ok, "applet": name, "version": version, "mode": mode,
            "result": result, "error": error.to_dict() if error else None,
            "duration_ms": duration_ms}


def _param_help(p: Param) -> str:
    bits = [p.help.rstrip(".") + "."]
    if p.type == "time":
        bits.append("Format: seconds, MM:SS or HH:MM:SS.")
    if p.min is not None or p.max is not None:
        lo = "-inf" if p.min is None else _fmt_number(p.min)
        hi = "+inf" if p.max is None else _fmt_number(p.max)
        bits.append(f"Range: {lo}..{hi}.")
    if p.default is not None and p.type != "boolean":
        bits.append(f"Default: {p.default}.")
    if p.required and not p.positional:
        bits.append("Required.")
    return " ".join(bits)


def build_parser(spec: AppletSpec,
                 argv: list[str] | None = None) -> argparse.ArgumentParser:
    modes = ["auto"] + (["mcp"] if spec.supports_mcp else []) + \
            (["ffmpeg"] if spec.supports_ffmpeg else [])
    epilog_parts = []
    if spec.examples:
        epilog_parts.append("examples:\n" + "\n".join(
            f"  {e}" for e in spec.examples))
    epilog_parts.append(
        "output contract:\n"
        "  stdout carries only the result; logs and errors go to stderr.\n"
        "  --json prints exactly one JSON object:\n"
        '    {"ok": bool, "applet": str, "version": str, "mode": "mcp"|"ffmpeg",\n'
        '     "result": {...}|null, "error": {"code","message","exit_code","hint"?}|null,\n'
        '     "duration_ms": int}\n'
        "  --json never prompts. Without it, parameters are confirmed on a\n"
        "  terminal unless --yes is given; scripts/agents should pass --yes or --json.")
    epilog_parts.append(EXIT_CODE_HELP)
    parser = _Parser(
        prog=spec.name, description=spec.description,
        epilog="\n\n".join(epilog_parts), allow_abbrev=False,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser._applet_name = spec.name  # for JSON usage errors
    parser._applet_version = spec.version
    effective_argv = list(sys.argv[1:]) if argv is None else list(argv)
    parser._json_requested = _scan_json_requested(effective_argv)
    parser._error_mode = _scan_error_mode(spec, effective_argv)

    group = parser.add_argument_group("applet parameters")
    for p in spec.params:
        kwargs: dict[str, Any] = {"help": _param_help(p)}
        if p.type == "boolean":
            kwargs.update(action="store_true", default=bool(p.default))
        else:
            kwargs["type"] = {"integer": parse_integer, "number": parse_number,
                              "time": parse_time}.get(p.type, str)
            kwargs["default"] = p.default
            if p.choices:
                kwargs["choices"] = p.choices
            kwargs["metavar"] = p.metavar or (
                "FILE" if p.type.startswith("file") else
                "DIR" if p.type == "directory" else
                "TIME" if p.type == "time" else p.name.upper())
        if p.positional:
            if not p.required and p.default is None:
                kwargs["nargs"] = "?"
            group.add_argument(p.name, **kwargs)
        else:
            if p.required:
                kwargs["required"] = True
            group.add_argument("--" + p.name.replace("_", "-"),
                               dest=p.name, **kwargs)

    common = parser.add_argument_group("common options (every applet)")
    common.add_argument("--mode", choices=modes, default="auto", metavar="MODE",
                        help="Backend: 'mcp' talks to the mcplive MCP server "
                             "over stdio; 'ffmpeg' runs ffmpeg directly (no "
                             "MCP support needed); 'auto' picks mcp when "
                             "--mcp-command/$MCPLIVE_MCP_COMMAND is set, "
                             "otherwise ffmpeg. Default: auto.")
    common.add_argument("--mcp-command", metavar="CMD",
                        default=os.environ.get("MCPLIVE_MCP_COMMAND"),
                        help="MCP server command for --mode mcp, split like a "
                             "shell line but never run via a shell, e.g. "
                             "'mcplive --mcp-stdio'. "
                             "Default: $MCPLIVE_MCP_COMMAND.")
    common.add_argument("--mcp-timeout", type=_parse_timeout, default=60.0,
                        metavar="SEC",
                        help="Seconds to wait for each MCP response "
                             "(must be > 0). Default: 60.")
    common.add_argument("--ffmpeg", default="ffmpeg", metavar="PATH",
                        help="ffmpeg executable for --mode ffmpeg. Default: ffmpeg.")
    common.add_argument("--ffprobe", default="ffprobe", metavar="PATH",
                        help="ffprobe executable. Default: ffprobe.")
    common.add_argument("--overwrite", action="store_true",
                        help="Replace the output file if it already exists. "
                             "Without it, an existing output is an error (exit 3).")
    common.add_argument("--pick-input", action="store_true",
                        help="Choose the input file in the native file dialog "
                             "instead of passing its path (desktop only).")
    common.add_argument("--yes", "-y", action="store_true",
                        help="Do not ask for confirmation of the parameters.")
    common.add_argument("--confirm", action="store_true",
                        help="Always ask for confirmation, even without a "
                             "terminal (fails with exit 6 if stdin is closed). "
                             "Ignored with --json/--yes.")
    common.add_argument("--dry-run", action="store_true",
                        help="Validate and show what would run, change nothing.")
    common.add_argument("--json", action="store_true",
                        help="Print exactly one JSON object on stdout "
                             "(see output contract below); never prompts.")
    common.add_argument("--quiet", "-q", action="store_true",
                        help="Suppress progress logs on stderr.")
    common.add_argument("--version", action=_VersionAction,
                        help="Print the applet version and exit.")
    return parser


def _validate(spec: AppletSpec, args: argparse.Namespace) -> None:
    for p in spec.params:
        value = getattr(args, p.name, None)
        if value is None:
            if p.required:
                raise AppletError("missing_parameter",
                                  f"missing required parameter: {p.name}",
                                  ExitCode.USAGE,
                                  hint=f"run '{spec.name} --help'")
            continue
        if p.type in ("integer", "number", "time"):
            if not _is_real_number(value):
                raise AppletError("parameter_out_of_range",
                                  f"--{p.name.replace('_', '-')} must be a "
                                  f"finite number, got {value!r}",
                                  ExitCode.INPUT)
            if p.min is not None and value < p.min:
                raise AppletError("parameter_out_of_range",
                                  f"--{p.name.replace('_', '-')} must be >= "
                                  f"{_fmt_number(p.min)}, got {_fmt_number(value)}",
                                  ExitCode.INPUT)
            if p.max is not None and value > p.max:
                raise AppletError("parameter_out_of_range",
                                  f"--{p.name.replace('_', '-')} must be <= "
                                  f"{_fmt_number(p.max)}, got {_fmt_number(value)}",
                                  ExitCode.INPUT)


def _resolve_mode(spec: AppletSpec, args: argparse.Namespace) -> str:
    return _resolve_mode_value(spec, args.mode, args.mcp_command)


def _summary(spec: AppletSpec, args: argparse.Namespace, mode: str) -> str:
    lines = [f"{spec.name} {spec.version}  (mode: {mode}"
             f"{', dry-run' if args.dry_run else ''})"]
    for p in spec.params:
        value = getattr(args, p.name, None)
        if value is not None and value is not False:
            lines.append(f"  {p.name}: {value}")
    if args.overwrite:
        lines.append("  overwrite: yes")
    return "\n".join(lines)


def _confirm(spec: AppletSpec, args: argparse.Namespace, mode: str) -> None:
    if args.json or args.yes:
        return
    try:
        interactive = sys.stdin.isatty() and sys.stdout.isatty()
    except Exception:
        interactive = False
    if not interactive and not args.confirm:
        return  # scripts/agents are never blocked by a prompt
    print(_summary(spec, args, mode), file=sys.stderr)
    print("Proceed? [y/N] ", end="", file=sys.stderr, flush=True)
    try:
        line = sys.stdin.readline()
    except (OSError, UnicodeError, EOFError, AttributeError, ValueError):
        line = ""
    if line == "":  # closed stdin: never hang, never guess "yes"
        raise AppletError("confirmation_required",
                          "confirmation required but stdin is closed",
                          ExitCode.NOT_CONFIRMED,
                          hint="pass --yes (or --json) to run unattended")
    if line.strip().lower() not in ("y", "yes", "s", "sim"):
        raise AppletError("not_confirmed", "cancelled at confirmation prompt",
                          ExitCode.NOT_CONFIRMED)


def _sanitize_result(value: Any) -> Any:
    """Make a handler result strictly JSON-safe, or raise TypeError.

    Path -> str, tuple/set -> list, bytes -> text, dict keys -> str,
    recursively. Non-finite floats and unknown objects are handler bugs:
    they must surface as an error envelope, never as invalid JSON
    (NaN/Infinity) on stdout with exit 0.
    """
    if value is None or isinstance(value, (bool, int, str)):
        return value
    if isinstance(value, float):
        if not math.isfinite(value):
            raise TypeError(f"non-finite float in result: {value!r}")
        return value
    if isinstance(value, Path):
        return str(value)
    if isinstance(value, (bytes, bytearray)):
        return bytes(value).decode("utf-8", "replace")
    if isinstance(value, dict):
        return {str(k): _sanitize_result(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_sanitize_result(v) for v in value]
    if isinstance(value, (set, frozenset)):
        return [_sanitize_result(v)
                for v in sorted(value, key=lambda v: repr(v))]
    raise TypeError(f"result value of type {type(value).__name__} "
                    f"is not JSON-serializable")


def _emit(spec: AppletSpec, args: argparse.Namespace, mode: str | None,
          *, ok: bool, result: dict | None, error: AppletError | None,
          started: float) -> int:
    duration_ms = int((time.monotonic() - started) * 1000)
    try:
        if args.json:
            # ensure_ascii: surrogate-escaped filenames stay valid JSON and
            # printable on any stdout encoding; allow_nan=False is a belt
            # over _sanitize_result's braces.
            print(json.dumps(_envelope(spec.name, spec.version, mode, ok=ok,
                                       result=result, error=error,
                                       duration_ms=duration_ms),
                             ensure_ascii=True, allow_nan=False), flush=True)
        elif ok:
            for key, value in (result or {}).items():
                print(f"{key}: {value}")
        else:
            assert error is not None
            print(f"error[{error.code}]: {error.message}", file=sys.stderr)
            if error.hint:
                print(f"hint: {error.hint}", file=sys.stderr)
    except BrokenPipeError:
        raise _BrokenPipe from None
    return int(ExitCode.OK if ok else error.exit_code)


def _debug_enabled() -> bool:
    return os.environ.get("MCPLIVE_APPLET_DEBUG", "").strip().lower() in \
        ("1", "true", "yes", "on")


def run_applet(spec: AppletSpec, argv: list[str] | None = None) -> int:
    """Parse, confirm, run the handler, emit. Returns the process exit code.

    Never raises SystemExit for --help/--version/usage errors: the code is
    returned, so embedding agents survive calling it in-process.
    """
    effective_argv = list(sys.argv[1:]) if argv is None else list(argv)
    if not all(isinstance(a, str) for a in effective_argv):
        raise TypeError("argv must be a list of strings")
    for stream in (sys.stdin, sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is not None:
            try:
                reconfigure(errors="backslashreplace")
            except Exception:
                pass
    parser = build_parser(spec, effective_argv)
    try:
        args = parser.parse_args(effective_argv)
    except SystemExit as e:  # --help / --version / usage error (already printed)
        return int(e.code) if isinstance(e.code, int) else 1
    except BrokenPipeError:
        return 141
    started = time.monotonic()
    # Resolve the mode up front so every error envelope carries it,
    # including picker/validation/confirmation failures.
    mode = _resolve_mode(spec, args)
    ctx: Context | None = None
    ok = False
    result: dict | None = None
    error: AppletError | None = None
    try:
        if args.pick_input:
            if not spec.pickable_input:
                raise AppletError("picker_not_supported",
                                  f"{spec.name} has no pickable input file",
                                  ExitCode.USAGE)
            # `applet --pick-input out.mp4`: argparse put out.mp4 in the
            # (optional) input positional; shift it to the required output.
            pickable = next(p for p in spec.params
                            if p.name == spec.pickable_input)
            later = [p for p in spec.params if p.positional and p.required
                     and getattr(args, p.name) is None]
            current = getattr(args, spec.pickable_input)
            if current is not None and pickable.positional and later:
                setattr(args, later[0].name, current)
                setattr(args, spec.pickable_input, None)
                current = None
            elif current is not None:
                raise AppletError(
                    "conflicting_parameters",
                    f"pass either the {spec.pickable_input} path or "
                    f"--pick-input, not both", ExitCode.USAGE)
            if current is None:
                picked = pick_file(f"{spec.name}: choose input file")
                if picked is None:
                    raise AppletError("picker_cancelled",
                                      "file selection cancelled",
                                      ExitCode.NOT_CONFIRMED)
                setattr(args, spec.pickable_input, str(picked))
        if spec.pickable_input and getattr(args, spec.pickable_input) is None:
            raise AppletError(
                "missing_parameter",
                f"missing {spec.pickable_input.upper()} argument",
                ExitCode.USAGE,
                hint=f"pass the input path, or use --pick-input; "
                     f"see '{spec.name} --help'")
        _validate(spec, args)
        _confirm(spec, args, mode)
        ctx = Context(spec=spec, mode=mode, args=args)
        raw_result = spec.handler(ctx, args) or {}
        if not isinstance(raw_result, dict):
            raise AppletError("bad_result", "handler must return a dict",
                              ExitCode.ERROR)
        try:
            result = _sanitize_result(raw_result)
        except TypeError as e:
            raise AppletError("bad_result", str(e), ExitCode.ERROR) from e
        ok = True
    except AppletError as e:
        error = e
    except KeyboardInterrupt:
        error = AppletError("interrupted", "interrupted",
                            ExitCode.INTERRUPTED)
    except BrokenPipeError:
        return 141
    except SystemExit as e:  # handler called sys.exit(): not the contract
        error = AppletError("internal_error",
                            f"handler exited via SystemExit({e.code!r}) "
                            f"instead of returning a result", ExitCode.ERROR)
    except Exception as e:  # never leak a traceback as the contract
        if _debug_enabled():
            raise
        error = AppletError("internal_error",
                            f"{type(e).__name__}: {e}", ExitCode.ERROR,
                            hint="set MCPLIVE_APPLET_DEBUG=1 for a traceback")
    finally:
        if ctx is not None:
            ctx.close()
    try:
        return _emit(spec, args, mode, ok=ok, result=result, error=error,
                     started=started)
    except _BrokenPipe:
        return 141


def _silence_broken_pipes() -> None:
    """Point stdout/stderr at devnull so interpreter shutdown flushing
    cannot turn our 141 into a 120 with 'Exception ignored' noise."""
    try:
        devnull = os.open(os.devnull, os.O_WRONLY)
        for stream in (sys.stdout, sys.stderr):
            try:
                os.dup2(devnull, stream.fileno())
            except Exception:
                pass
    except Exception:
        pass


def main(spec: AppletSpec) -> None:
    try:
        code = run_applet(spec)
    except BrokenPipeError:
        code = 141
    if code == 141:
        _silence_broken_pipes()
    sys.exit(code)
