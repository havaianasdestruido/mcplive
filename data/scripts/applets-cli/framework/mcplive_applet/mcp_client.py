"""Minimal MCP stdio client (newline-delimited JSON-RPC 2.0).

Speaks the legacy lifecycle the mcplive server implements:
``initialize`` (protocol 2025-11-25) -> ``notifications/initialized`` ->
``tools/list`` / ``tools/call`` / ``ping``. No third-party dependencies.

The server command comes from ``--mcp-command`` or ``$MCPLIVE_MCP_COMMAND``
(e.g. ``mcplive --mcp-stdio``); it is split with shlex, never run via a shell.
Server stderr is drained on a thread so a chatty server cannot deadlock us,
and the tail is attached to errors.

Stability contract: every request has ONE overall deadline (a server
flooding notifications or non-JSON noise cannot extend it), malformed
responses become AppletError(exit 5) instead of raw AttributeError, and
close() is bounded even if the server ignores stdin EOF.
"""
from __future__ import annotations

import json
import math
import queue
import shlex
import subprocess
import threading
import time
from collections import deque

from .errors import AppletError, ExitCode

PROTOCOL_VERSION = "2025-11-25"
_MAX_NOTIFICATIONS = 100


def split_command(command: str | list[str] | tuple[str, ...] | None) -> list[str]:
    if command is None:
        return []
    if isinstance(command, str):
        try:
            return shlex.split(command)
        except ValueError as e:  # unbalanced quotes etc.
            raise AppletError("mcp_bad_command",
                              f"could not parse MCP server command "
                              f"{command!r}: {e}", ExitCode.USAGE,
                              hint="quote it like a shell line, e.g. "
                                   "--mcp-command 'mcplive --mcp-stdio'") from e
    if isinstance(command, (list, tuple)) and \
            all(isinstance(part, str) for part in command):
        return list(command)
    raise AppletError("mcp_bad_command",
                      f"MCP server command must be a string or list of "
                      f"strings, got {type(command).__name__}",
                      ExitCode.USAGE)


def _validate_timeout(timeout: float) -> float:
    if isinstance(timeout, bool) or not isinstance(timeout, (int, float)) \
            or not math.isfinite(float(timeout)) or float(timeout) <= 0:
        raise AppletError("invalid_timeout",
                          f"timeout must be a finite number > 0 seconds, "
                          f"got {timeout!r}", ExitCode.USAGE)
    return float(timeout)


class McpStdioClient:
    def __init__(self, command: str | list[str] | None, *,
                 timeout: float = 60.0,
                 client_name: str = "mcplive-applet",
                 client_version: str = "1.0.0"):
        self.command = split_command(command)
        self.timeout = _validate_timeout(timeout)
        self.client_name = client_name
        self.client_version = client_version
        self.server_info: dict = {}
        self.notifications: list[dict] = []
        self.notifications_dropped = 0
        self._proc: subprocess.Popen | None = None
        self._lines: queue.Queue = queue.Queue()
        self._stderr_tail: deque[str] = deque(maxlen=20)
        self._stderr_thread: threading.Thread | None = None
        self._next_id = 0

    # -- lifecycle ---------------------------------------------------------
    def __enter__(self) -> "McpStdioClient":
        self.start()
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def start(self) -> dict:
        if self._proc is not None and self._proc.poll() is None:
            return {"serverInfo": self.server_info}  # already started
        if not self.command:
            raise AppletError("mcp_no_command", "no MCP server command given",
                              ExitCode.UNAVAILABLE,
                              hint="pass --mcp-command 'mcplive --mcp-stdio' "
                                   "or set MCPLIVE_MCP_COMMAND, or use --mode ffmpeg")
        self._lines = queue.Queue()
        self._stderr_tail.clear()
        self.notifications = []
        self.notifications_dropped = 0
        try:
            self._proc = subprocess.Popen(
                self.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, text=True, encoding="utf-8",
                errors="replace", bufsize=1)
        except (OSError, ValueError) as e:
            self._proc = None
            raise AppletError("mcp_spawn_failed",
                              f"could not start MCP server {self.command!r}: {e}",
                              ExitCode.UNAVAILABLE,
                              hint="check --mcp-command, or use --mode ffmpeg "
                                   "(no MCP needed)") from e
        threading.Thread(target=self._pump_stdout, args=(self._proc,),
                         daemon=True).start()
        self._stderr_thread = threading.Thread(
            target=self._pump_stderr, args=(self._proc,), daemon=True)
        self._stderr_thread.start()
        try:
            result = self.request("initialize", {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {},
                "clientInfo": {"name": self.client_name,
                               "version": self.client_version},
            })
            if not isinstance(result, dict):
                raise AppletError(
                    "mcp_protocol_error",
                    f"MCP initialize returned {type(result).__name__}, "
                    f"expected an object{self._tail()}",
                    ExitCode.BACKEND_FAILED)
            info = result.get("serverInfo")
            self.server_info = info if isinstance(info, dict) else {}
            self.notify("notifications/initialized")
        except BaseException:
            self.close(grace=0.5)  # never leak a half-started server
            raise
        return result

    def close(self, grace: float = 2.0) -> None:
        """Bounded shutdown: stdin EOF -> terminate -> kill, always reaped."""
        proc, self._proc = self._proc, None
        if proc is None:
            return
        try:
            if proc.stdin:
                proc.stdin.close()
        except Exception:
            pass
        for action, wait in ((None, grace), (proc.terminate, 1.0),
                             (proc.kill, 1.0)):
            if proc.poll() is not None:
                break
            if action is not None:
                try:
                    action()
                except Exception:
                    pass
            try:
                proc.wait(timeout=wait)
                break
            except Exception:
                continue
        try:
            proc.wait(timeout=1)
        except Exception:
            pass
        for stream in (proc.stdout, proc.stderr):
            try:
                if stream:
                    stream.close()
            except Exception:
                pass

    # -- transport ---------------------------------------------------------
    def _pump_stdout(self, proc: subprocess.Popen) -> None:
        try:
            assert proc.stdout
            for line in proc.stdout:
                if line.strip():
                    self._lines.put(line)
        except Exception:
            pass
        finally:
            self._lines.put(None)  # EOF sentinel, always delivered

    def _pump_stderr(self, proc: subprocess.Popen) -> None:
        try:
            assert proc.stderr
            for line in proc.stderr:
                self._stderr_tail.append(line.rstrip())
        except Exception:
            pass

    def _send(self, payload: dict) -> None:
        if not self._proc or not self._proc.stdin:
            raise AppletError("mcp_not_started", "MCP client is not started",
                              ExitCode.UNAVAILABLE)
        try:
            encoded = json.dumps(payload, allow_nan=False)
        except (TypeError, ValueError) as e:
            raise AppletError("mcp_bad_arguments",
                              f"arguments are not JSON-serializable: {e}",
                              ExitCode.USAGE) from e
        try:
            self._proc.stdin.write(encoded + "\n")
            self._proc.stdin.flush()
        except (BrokenPipeError, OSError, ValueError) as e:
            raise AppletError("mcp_broken_pipe",
                              f"MCP server closed its stdin: {e}{self._tail()}",
                              ExitCode.BACKEND_FAILED) from e

    def _tail(self) -> str:
        return ("\nserver stderr (tail):\n" + "\n".join(self._stderr_tail)
                if self._stderr_tail else "")

    def notify(self, method: str, params: dict | None = None) -> None:
        msg: dict = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        self._send(msg)

    def request(self, method: str, params: dict | None = None,
                timeout: float | None = None):
        deadline_seconds = self.timeout if timeout is None \
            else _validate_timeout(timeout)
        self._next_id += 1
        req_id = self._next_id
        msg: dict = {"jsonrpc": "2.0", "id": req_id, "method": method}
        if params is not None:
            msg["params"] = params
        self._send(msg)
        # ONE overall deadline: notifications / noise / other ids do not
        # extend it (a flooding server must still time out on schedule).
        deadline = time.monotonic() + deadline_seconds
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AppletError(
                    "mcp_timeout",
                    f"MCP server did not answer {method!r} within "
                    f"{deadline_seconds:g}s{self._tail()}", ExitCode.TIMEOUT,
                    hint="raise --mcp-timeout, or use --mode ffmpeg")
            try:
                line = self._lines.get(timeout=remaining)
            except queue.Empty:
                continue  # loop re-checks the deadline and raises there
            if line is None:
                if self._stderr_thread is not None:
                    self._stderr_thread.join(timeout=0.3)  # capture the tail
                raise AppletError("mcp_eof",
                                  f"MCP server exited while waiting for "
                                  f"{method!r}{self._tail()}",
                                  ExitCode.BACKEND_FAILED)
            try:
                resp = json.loads(line)
            except (json.JSONDecodeError, ValueError):
                continue  # non-JSON noise on stdout: skip, keep waiting
            if not isinstance(resp, dict):
                continue  # JSON, but not a JSON-RPC message: noise
            resp_id = resp.get("id")
            if resp_id != req_id and str(resp_id) != str(req_id):
                if "method" in resp:  # server notification/request: stash it
                    if len(self.notifications) >= _MAX_NOTIFICATIONS:
                        self.notifications.pop(0)
                        self.notifications_dropped += 1
                    self.notifications.append(resp)
                continue
            if "error" in resp and resp["error"] is not None:
                err = resp["error"]
                if isinstance(err, dict):
                    detail = f"({err.get('code')}): " \
                             f"{err.get('message', 'unknown error')}"
                else:
                    detail = f": {err}"
                raise AppletError("mcp_rpc_error",
                                  f"MCP {method} failed {detail}{self._tail()}",
                                  ExitCode.BACKEND_FAILED)
            return resp.get("result")

    # -- tools -------------------------------------------------------------
    def list_tools(self) -> list[dict]:
        result = self.request("tools/list")
        if result is None:
            return []
        if not isinstance(result, dict) or \
                not isinstance(result.get("tools", []), list):
            raise AppletError("mcp_protocol_error",
                              "MCP tools/list returned a malformed result",
                              ExitCode.BACKEND_FAILED)
        return [t for t in result.get("tools", []) if isinstance(t, dict)]

    def ping(self) -> dict:
        result = self.request("ping")
        if isinstance(result, dict):
            return result
        return {} if result is None else {"value": result}

    def call_tool(self, name: str, arguments: dict | None = None,
                  timeout: float | None = None) -> dict:
        """Call a tool; returns structuredContent if present, else parsed text.

        Raises AppletError(exit 5) when the tool reports isError or the
        result shape is not a JSON-RPC tools/call object.
        """
        result = self.request("tools/call",
                              {"name": name, "arguments": arguments or {}},
                              timeout=timeout)
        if result is None:
            result = {}
        if not isinstance(result, dict):
            raise AppletError(
                "mcp_protocol_error",
                f"MCP tool {name!r} returned {type(result).__name__}, "
                f"expected an object", ExitCode.BACKEND_FAILED)
        content = result.get("content", [])
        if not isinstance(content, list):
            raise AppletError(
                "mcp_protocol_error",
                f"MCP tool {name!r} returned non-list content",
                ExitCode.BACKEND_FAILED)
        text = "\n".join(c.get("text", "") for c in content
                         if isinstance(c, dict) and c.get("type") == "text"
                         and isinstance(c.get("text", ""), str)).strip()
        if result.get("isError"):
            raise AppletError("mcp_tool_error",
                              f"MCP tool {name!r} failed: {text or 'no details'}",
                              ExitCode.BACKEND_FAILED)
        structured = result.get("structuredContent")
        if isinstance(structured, dict):
            return structured
        if structured is not None:
            return {"value": structured}
        try:
            parsed = json.loads(text)
            return parsed if isinstance(parsed, dict) else {"value": parsed}
        except (json.JSONDecodeError, ValueError):
            return {"text": text}
