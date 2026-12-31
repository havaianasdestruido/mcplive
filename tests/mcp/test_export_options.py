#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Phase 13 export{} contract tests (a15), table-driven, no binary needed.

Spawns an MCP stdio server (default: bundled mock_server.py, which
mirrors render_tools.cpp applyExportOptions/validateParams) and checks
the dry_run mapping + teaching errors for every export field, platform,
format default, params override and whitelist refusal.

Against the real server the same table should hold for the cases marked
real-safe, but a real dry_run needs an open project with timeline
duration, so pass --server only with a project argument / prepared
project; the default mock run is the CI gate here. Golden 83 pins the
subset that must match both.

Run: python3 tests/mcp/test_export_options.py [--server "cmd args..."]
Exit: 0 all pass, 1 failures.
"""

import argparse
import json
import shlex
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent


class Client:
    def __init__(self, command):
        self.proc = subprocess.Popen(
            command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True)
        self.next_id = 0

    def call(self, method, params=None):
        self.next_id += 1
        request = {"jsonrpc": "2.0", "id": self.next_id, "method": method}
        if params is not None:
            request["params"] = params
        self.proc.stdin.write(json.dumps(request) + "\n")
        self.proc.stdin.flush()
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError(
                    f"server closed stdout; stderr: {self.proc.stderr.read()}")
            message = json.loads(line)
            if message.get("id") == self.next_id:
                return message

    def tool(self, name, arguments):
        message = self.call("tools/call", {"name": name, "arguments": arguments})
        result = message.get("result") or {}
        structured = dict(result.get("structuredContent") or {})
        # Error text lives in content[] (structured may be empty).
        structured["_content_text"] = " ".join(
            part.get("text", "") for part in result.get("content") or []
            if isinstance(part, dict))
        return structured, bool(result.get("isError"))

    def close(self):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


# (note, extra args, expected params subset or None, error substring or None)
CASES = [
    # platform presets
    ("youtube", {"export": {"platform": "youtube"}},
     {"width": "1920", "height": "1080", "crf": "18", "ab": "192k"}, None),
    ("youtube-4k", {"export": {"platform": "youtube-4k"}},
     {"width": "3840", "height": "2160"}, None),
    ("reels", {"export": {"platform": "reels"}},
     {"width": "1080", "height": "1920", "crf": "20", "ab": "160k"}, None),
    ("tiktok", {"export": {"platform": "tiktok"}}, {"width": "1080"}, None),
    ("shorts", {"export": {"platform": "shorts"}}, {"height": "1920"}, None),
    ("square", {"export": {"platform": "square"}},
     {"width": "1080", "height": "1080"}, None),
    ("platform case-insensitive", {"export": {"platform": "Reels"}},
     {"width": "1080"}, None),
    ("unknown platform teaches", {"export": {"platform": "myspace"}},
     None, "youtube"),
    # typed fields override platform/format
    ("explicit size beats platform",
     {"export": {"platform": "reels", "width": 720, "height": 1280}},
     {"width": "720", "height": "1280"}, None),
    ("fps fractional", {"export": {"fps": 29.97}}, {"r": "29.97"}, None),
    ("fps int", {"export": {"fps": 60}}, {"r": "60"}, None),
    ("codecs", {"export": {"video_codec": "libx265", "audio_codec": "libopus"}},
     {"vcodec": "libx265", "acodec": "libopus"}, None),
    ("crf bounds ok", {"export": {"crf": 0}}, {"crf": "0"}, None),
    ("bitrates", {"export": {"video_bitrate": "12M", "audio_bitrate": "192k"}},
     {"vb": "12M", "ab": "192k"}, None),
    ("audio shape", {"export": {"sample_rate": 48000, "channels": 2}},
     {"ar": "48000", "ac": "2"}, None),
    ("encoder preset+gop+pix_fmt",
     {"export": {"encoder_preset": "slow", "gop": 50, "pix_fmt": "yuv422p"}},
     {"preset": "slow", "g": "50", "pix_fmt": "yuv422p"}, None),
    # range / enum errors teach
    ("width too small", {"export": {"width": 8}}, None, "16..7680"),
    ("width too big", {"export": {"width": 99999}}, None, "width"),
    ("height too big", {"export": {"height": 9999}}, None, "height"),
    ("crf too big", {"export": {"crf": 52}}, None, "0..51"),
    ("crf negative", {"export": {"crf": -1}}, None, "crf"),
    ("fps zero", {"export": {"fps": 0}}, None, "fps"),
    ("fps too big", {"export": {"fps": 1000}}, None, "fps"),
    ("channels zero", {"export": {"channels": 0}}, None, "channels"),
    ("sample_rate low", {"export": {"sample_rate": 1000}}, None, "sample_rate"),
    ("gop zero", {"export": {"gop": 0}}, None, "gop"),
    ("bad video codec lists valid", {"export": {"video_codec": "wmv3"}},
     None, "libx264"),
    ("bad audio codec lists valid", {"export": {"audio_codec": "wma"}},
     None, "aac"),
    ("bad encoder preset", {"export": {"encoder_preset": "ludicrous"}},
     None, "medium"),
    ("bad pix_fmt", {"export": {"pix_fmt": "rgb24"}}, None, "yuv420p"),
    ("unknown export key teaches", {"export": {"bitrate": "12M"}},
     None, "video_bitrate"),
    ("bitrate with separator refused", {"export": {"video_bitrate": "12M;rm"}},
     None, "token"),
    # format defaults + params overrides
    ("default format mp4", {}, {"f": "mp4", "vcodec": "libx264",
                                "movflags": "+faststart"}, None),
    ("webm defaults", {"format": "webm"},
     {"f": "webm", "vcodec": "libvpx-vp9", "acodec": "libopus"}, None),
    ("mp3 defaults", {"format": "mp3", "output_path": "/tmp/a15.mp3"},
     {"f": "mp3", "acodec": "libmp3lame"}, None),
    ("unknown format teaches", {"format": "avi"}, None, "mp4"),
    ("params override format", {"params": {"crf": "20"}},
     {"crf": "20", "f": "mp4"}, None),
    ("export beats params", {"params": {"crf": "30"}, "export": {"crf": 18}},
     {"crf": "18"}, None),
    ("preset+format conflict", {"preset": "X", "format": "mp4"},
     None, "not both"),
    ("params target refused", {"params": {"target": "/tmp/evil.mp4"}},
     None, "whitelist"),
    ("params path value refused", {"params": {"vcodec": "/usr/bin/x"}},
     None, "token"),
    ("params placeholder refused", {"params": {"crf": "%quality"}},
     None, "token"),
    ("params numeric value", {"params": {"crf": 20}}, {"crf": "20"}, None),
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", default=None,
                        help="MCP server command (default: bundled mock)")
    args = parser.parse_args()
    command = (shlex.split(args.server) if args.server
               else [sys.executable, str(HERE / "mock_server.py")])
    client = Client(command)
    failures = 0
    try:
        client.call("initialize", {
            "protocolVersion": "2025-11-25", "capabilities": {},
            "clientInfo": {"name": "test-export-options", "version": "0.1.0"}})
        _, is_error = client.tool("project", {"action": "new"})
        if is_error:
            print("FAIL setup: project new"); return 1
        for i, (note, extra, want_params, want_error) in enumerate(CASES):
            arguments = {"action": "start", "dry_run": True,
                         "output_path": f"/tmp/mcplive-a15-{i}.mp4"}
            arguments.update(extra)
            structured, is_error = client.tool("render", arguments)
            if want_error is not None:
                text = json.dumps(structured)
                ok = is_error and want_error.lower() in text.lower()
                detail = f"isError={is_error} structured={text[:200]}"
            else:
                params = structured.get("params") or {}
                ok = (not is_error and structured.get("dry_run") is True
                      and all(params.get(k) == v for k, v in want_params.items()))
                detail = f"isError={is_error} params={params}"
            print(f"{'PASS' if ok else 'FAIL'} export: {note}")
            if not ok:
                failures += 1
                print(f"  want params={want_params} error~{want_error!r}; got {detail}")
    finally:
        client.close()
    print(f"test_export_options: {len(CASES) - failures}/{len(CASES)} passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
