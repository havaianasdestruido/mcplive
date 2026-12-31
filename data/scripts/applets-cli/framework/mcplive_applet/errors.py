"""Exit codes and errors shared by every mcplive applet.

The codes are part of the public contract: a weak agent (or a shell script)
must be able to branch on them without parsing prose. They are printed in
every applet's ``--help`` epilogue; do not renumber them.
"""
from __future__ import annotations

import enum


class ExitCode(enum.IntEnum):
    OK = 0               # success; result on stdout
    ERROR = 1            # applet-level failure not covered below
    USAGE = 2            # bad/missing arguments (argparse convention)
    INPUT = 3            # input missing/invalid, output exists, bad range
    UNAVAILABLE = 4      # backend missing: ffmpeg, MCP server, file picker
    BACKEND_FAILED = 5   # ffmpeg exited != 0, MCP tool/RPC returned an error
    NOT_CONFIRMED = 6    # user declined, or confirmation needed but no TTY
    TIMEOUT = 7          # backend did not answer in time
    INTERRUPTED = 130    # Ctrl-C (128 + SIGINT)


EXIT_CODE_HELP = """\
exit codes:
  0  success
  1  applet error (see message)
  2  usage error: bad or missing arguments
  3  input problem: file not found/invalid, output exists, value out of range
  4  backend unavailable: ffmpeg/ffprobe, MCP server or file picker not found
  5  backend failed: ffmpeg exited non-zero or MCP tool returned an error
  6  not confirmed: declined at the prompt, or --confirm without a terminal
  7  timeout waiting for the backend
  130 interrupted (Ctrl-C)"""


class AppletError(Exception):
    """An error with a stable machine-readable code and a documented exit code."""

    def __init__(self, code: str, message: str,
                 exit_code: ExitCode = ExitCode.ERROR, hint: str | None = None):
        if not isinstance(code, str) or not code:
            raise ValueError("AppletError code must be non-empty text")
        if not isinstance(message, str) or not message:
            raise ValueError("AppletError message must be non-empty text")
        if hint is not None and not isinstance(hint, str):
            raise ValueError("AppletError hint must be text or None")
        super().__init__(message)
        self.code = code
        self.message = message
        self.exit_code = ExitCode(exit_code)
        self.hint = hint

    def to_dict(self) -> dict:
        d = {"code": self.code, "message": self.message,
             "exit_code": int(self.exit_code)}
        if self.hint:
            d["hint"] = self.hint
        return d
