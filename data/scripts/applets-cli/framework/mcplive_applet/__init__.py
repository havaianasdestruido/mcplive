"""Common framework for mcplive applets (Phase 23).

Usage in an applet::

    from mcplive_applet import AppletSpec, Param, main

    def handler(ctx, args): ...        # return a dict result
    main(AppletSpec(name="my-applet", description="...", params=[...],
                    handler=handler, examples=["my-applet in.mp4 out.mp4"]))

Every applet then shares: excellent --help, --json envelope, documented
exit codes, parameter confirmation, optional native file picker, an MCP
stdio client (--mode mcp) and a direct-ffmpeg fallback (--mode ffmpeg)
for agents without MCP support.
"""
from .cli import (AppletSpec, Context, Param, build_parser, main,
                  parse_integer, parse_number, parse_time, run_applet)
from .errors import AppletError, ExitCode
from .ffmpeg_direct import (check_input_file, check_output_file, ffprobe_json,
                            media_duration, require_binary, run_ffmpeg)
from .mcp_client import McpStdioClient
from .picker import pick_file

__version__ = "1.0.0"
__all__ = [
    "AppletSpec", "Context", "Param", "build_parser", "main", "parse_time",
    "run_applet", "parse_integer", "parse_number",
    "AppletError", "ExitCode", "check_input_file",
    "check_output_file", "ffprobe_json", "media_duration", "require_binary",
    "run_ffmpeg", "McpStdioClient", "pick_file", "__version__",
]
