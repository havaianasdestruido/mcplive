#!/usr/bin/env python3
"""Example applet: trim a clip. Proves the framework end to end.

  --mode ffmpeg (default when no MCP command is configured): real trim via
  ffmpeg, stream-copy by default, --reencode for frame accuracy.
  --mode mcp: delegates to an MCP tool on the mcplive server (--mcp-tool).
  --dry-run: prints the ffmpeg command / MCP call that would happen.
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from mcplive_applet import (AppletError, AppletSpec, ExitCode, Param,
                            check_input_file, check_output_file, main,
                            media_duration, run_ffmpeg)


def _seconds(value):
    # Fixed-point, not %g: %g loses precision on large/small offsets and
    # switches to exponent notation ffmpeg does not need to parse.
    text = f"{value:.6f}".rstrip("0").rstrip(".")
    return text or "0"


def handler(ctx, args):
    if args.end is not None and args.duration is not None:
        raise AppletError("conflicting_parameters",
                          "use either --duration or --end, not both",
                          ExitCode.USAGE)
    src = check_input_file(args.input)
    dst = check_output_file(args.output, overwrite=args.overwrite,
                            input_path=src)
    duration = args.duration
    if args.end is not None:
        duration = args.end - args.start
        if duration <= 0:
            raise AppletError("parameter_out_of_range",
                              f"--end ({args.end:g}s) must be after "
                              f"--start ({args.start:g}s)", ExitCode.INPUT)

    if ctx.mode == "mcp":
        arguments = {"input": str(src), "output": str(dst),
                     "start": args.start,
                     "reencode": args.reencode, "overwrite": args.overwrite}
        if duration is not None:  # omit, don't send null, for "to the end"
            arguments["duration"] = duration
        if args.dry_run:
            return {"dry_run": True, "mode": "mcp", "tool": args.mcp_tool,
                    "arguments": arguments}
        ctx.log(f"calling MCP tool {args.mcp_tool!r}")
        return {"mode": "mcp", "tool": args.mcp_tool,
                **ctx.mcp.call_tool(args.mcp_tool, arguments)}

    # A bare '-something.mp4' output would be parsed by ffmpeg as an
    # option; anchor it as a path. (The input is safe: it is -i's value.)
    dst_arg = str(dst)
    if not dst.is_absolute() and dst_arg.startswith("-"):
        dst_arg = "./" + dst_arg
    cmd = ["-ss", _seconds(args.start), "-i", str(src)]
    if duration is not None:
        cmd += ["-t", _seconds(duration)]
    cmd += (["-c:v", "libx264", "-c:a", "aac"] if args.reencode
            else ["-c", "copy"])
    cmd += ["-y" if args.overwrite else "-n", dst_arg]
    if args.dry_run:
        return {"dry_run": True, "mode": "ffmpeg",
                "command": [args.ffmpeg, *cmd]}
    ctx.log(f"trimming {src.name} -> {dst.name} "
            f"(start={args.start:g}s, duration={duration})")
    run_ffmpeg(cmd, ffmpeg=args.ffmpeg)
    # The trim already succeeded; a broken/missing ffprobe must not turn
    # it into a reported failure. Report duration as unknown instead.
    try:
        duration_seconds = media_duration(dst, ffprobe=args.ffprobe)
    except AppletError:
        duration_seconds = None
    try:
        size_bytes = dst.stat().st_size
    except OSError:
        size_bytes = None
    return {"mode": "ffmpeg", "input": str(src), "output": str(dst),
            "start_seconds": args.start,
            "duration_seconds": duration_seconds,
            "size_bytes": size_bytes}


SPEC = AppletSpec(
    name="trim-clip",
    description="Trim a video/audio file to [start, start+duration). "
                "Runs through the mcplive MCP server when one is configured, "
                "or directly with ffmpeg otherwise -- same arguments either way.",
    params=[
        Param("input", "Input media file", type="file-in",
              positional=True, required=False,
              metavar="INPUT"),
        Param("output", "Output media file (extension picks the container)",
              type="file-out", positional=True, required=True, metavar="OUTPUT"),
        Param("start", "Start offset into the input", type="time",
              default=0.0, min=0),
        Param("duration", "Length of the trimmed clip (default: to the end)",
              type="time", min=0.01),
        Param("end", "End offset into the input (alternative to --duration)",
              type="time", min=0),
        Param("reencode", "Re-encode (frame-accurate, slower) instead of "
                          "stream copy (fast, keyframe-aligned)",
              type="boolean"),
        Param("mcp_tool", "MCP tool name to call in --mode mcp; must exist "
                          "on the server (see its tools/list)",
              default="trim_clip"),
    ],
    handler=handler,
    pickable_input="input",
    examples=[
        "trim-clip in.mp4 out.mp4 --start 1:30 --duration 25",
        "trim-clip in.mp4 out.mp4 --start 90 --end 115 --reencode --overwrite",
        "trim-clip --pick-input out.mp4 --duration 10 --yes",
        "trim-clip in.mp4 out.mp4 --duration 10 --json   # for agents/scripts",
        "trim-clip in.mp4 out.mp4 --duration 10 --mode mcp "
        "--mcp-command 'mcplive --mcp-stdio'",
        "trim-clip in.mp4 out.mp4 --duration 10 --mode ffmpeg  # no MCP needed",
    ],
)

if __name__ == "__main__":
    main(SPEC)
