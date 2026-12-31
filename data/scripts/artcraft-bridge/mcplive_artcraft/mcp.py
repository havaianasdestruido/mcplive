"""Generic stdio MCP client for MCPLive + every Craft helper (Phase 32).

Newline-delimited JSON-RPC 2.0, legacy lifecycle
initialize -> notifications/initialized -> tools/list|tools/call.
Works for `mcplive --mcp` and `<app>-cli mcp [--compact] [--library DIR]`.
The server is treated as hostile/buggy (a11): total request deadline
(drip-feed cannot extend it), bounded notifications/line size, malformed
or non-object lines are McpError, server->client requests get an error
reply instead of hanging, and a failed start never leaks the child.
"""
from __future__ import annotations
import json, math, queue, shlex, subprocess, threading, time
from collections import deque

MAX_LINE = 32 * 1024 * 1024

class McpError(RuntimeError): pass

class McpClient:
    def __init__(self, command, *, timeout=60.0, name="mcplive-artcraft"):
        if isinstance(command, str):
            try: command = shlex.split(command)
            except ValueError as e: raise McpError(f"invalid MCP command: {e}") from None
        command = list(command)
        if not command or not all(isinstance(c, str) and c for c in command):
            raise McpError(f"invalid MCP command: {command!r}")
        if not math.isfinite(timeout) or timeout <= 0:
            raise McpError(f"invalid MCP timeout: {timeout!r}")
        self.command, self.timeout, self.name = command, timeout, name
        self.server_info, self.notifications = {}, deque(maxlen=100)
        self._proc, self._q, self._id = None, queue.Queue(), 0
        self._stderr = deque(maxlen=20)
        self._lock = threading.Lock()
    def __enter__(self): self.start(); return self
    def __exit__(self, *e): self.close()
    def start(self):
        if self._proc is not None: raise McpError("MCP client already started")
        try:
            self._proc = subprocess.Popen(self.command, stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, bufsize=1)
        except OSError as e: raise McpError(f"cannot start {self.command!r}: {e}") from None
        threading.Thread(target=self._pump, args=(self._proc,), daemon=True).start()
        threading.Thread(target=self._drain, args=(self._proc,), daemon=True).start()
        try:
            r = self.request("initialize", {"protocolVersion": "2025-06-18",
                "capabilities": {}, "clientInfo": {"name": self.name, "version": "1.0.0"}})
            self.server_info = r.get("serverInfo", {}) if isinstance(r, dict) else {}
            self.notify("notifications/initialized")
        except Exception:
            self.close()  # never leak the child on a failed handshake
            raise
        return r
    def close(self):
        p, self._proc = self._proc, None
        if p:
            try:
                p.stdin.close(); p.wait(timeout=5)
            except Exception:
                try: p.kill(); p.wait(timeout=5)
                except Exception: pass
            for f in (p.stdout, p.stderr):
                try: f.close()
                except Exception: pass
    def _pump(self, proc):
        try:
            while True:
                line = proc.stdout.readline(MAX_LINE + 1)
                if not line: break
                if len(line) > MAX_LINE:
                    self._q.put(("oversize", len(line))); return
                if line.strip(): self._q.put(line)
        except (OSError, ValueError):
            pass
        self._q.put(None)
    def _drain(self, proc):
        try:
            for line in proc.stderr: self._stderr.append(line.rstrip())
        except (OSError, ValueError):
            pass
    def _send(self, obj):
        if self._proc is None: raise McpError("MCP client not started")
        try:
            self._proc.stdin.write(json.dumps(obj, allow_nan=False) + "\n")
            self._proc.stdin.flush()
        except (OSError, ValueError) as e:
            raise McpError(f"cannot talk to MCP server: {e}") from None
    def notify(self, method, params=None):
        self._send({"jsonrpc": "2.0", "method": method, **({"params": params} if params else {})})
    def request(self, method, params=None):
        with self._lock:  # one in-flight request: replies cannot be misfiled
            self._id += 1; rid = self._id
            self._send({"jsonrpc": "2.0", "id": rid, "method": method, "params": params or {}})
            deadline = time.monotonic() + self.timeout  # total, not per line
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise McpError(f"timeout waiting {method}; stderr: {list(self._stderr)}")
                try: line = self._q.get(timeout=remaining)
                except queue.Empty:
                    raise McpError(f"timeout waiting {method}; stderr: {list(self._stderr)}")
                if line is None:
                    raise McpError(f"server exited during {method}; stderr: {list(self._stderr)}")
                if isinstance(line, tuple):
                    raise McpError(f"server sent oversize line (>{MAX_LINE} bytes) during {method}")
                try: msg = json.loads(line)
                except ValueError:
                    raise McpError(f"server sent non-JSON line during {method}: {line[:200]!r}") from None
                if not isinstance(msg, dict):
                    raise McpError(f"server sent non-object JSON during {method}: {line[:200]!r}")
                if msg.get("id") != rid:
                    if "method" in msg and "id" in msg:  # server->client request
                        if msg["method"] == "ping":
                            self._send({"jsonrpc": "2.0", "id": msg["id"], "result": {}})
                        else:
                            self._send({"jsonrpc": "2.0", "id": msg["id"], "error": {
                                "code": -32601,
                                "message": f"bridge client does not support {msg['method']}"}})
                    else:
                        self.notifications.append(msg)
                    continue
                if "error" in msg: raise McpError(f"{method}: {msg['error']}")
                return msg.get("result", {})
    def tools(self):
        r = self.request("tools/list")
        if not isinstance(r, dict) or not isinstance(r.get("tools", []), list):
            raise McpError("tools/list result has no tools array")
        return r.get("tools", [])
    def call(self, tool, arguments=None):
        r = self.request("tools/call", {"name": tool, "arguments": arguments or {}})
        if isinstance(r, dict) and r.get("isError"):
            raise McpError(f"tool {tool} failed: {r.get('content')}")
        return r
