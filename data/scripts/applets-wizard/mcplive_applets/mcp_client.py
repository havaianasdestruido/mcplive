# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Cliente MCP stdio mínimo (JSON-RPC, uma mensagem por linha).

Reaproveita o protocolo do ``~/workspace/mcplive-build/mcpclient.py``
(initialize ``2025-11-25`` + ``notifications/initialized`` + ``tools/call``),
mas genérico: o comando do servidor vem de ``--mcp-cmd`` /
``MCPLIVE_MCP_CMD`` (ex.: ``kdenlive --mcp``) em vez do caminho fixo da
Fase 8, tem timeout, ignora notificações do servidor e transforma
``isError`` em exceção com a mensagem da tool.
"""
from __future__ import annotations

import json
import os
import queue
import shlex
import subprocess
import threading
import time
from typing import Optional

PROTOCOL_VERSION = "2025-11-25"


class McpError(RuntimeError):
    pass


def default_command(explicit: Optional[str] = None) -> Optional[str]:
    return explicit or os.environ.get("MCPLIVE_MCP_CMD") or None


class McpStdioClient:
    def __init__(self, command: str, roots: Optional[str] = None,
                 timeout: float = 60.0, env: Optional[dict] = None):
        if not command:
            raise McpError(
                "nenhum servidor MCP configurado: passe --mcp-cmd 'kdenlive --mcp' "
                "ou defina MCPLIVE_MCP_CMD.")
        full_env = dict(os.environ)
        if roots:
            full_env["MCPLIVE_MCP_ROOTS"] = roots
        if env:
            full_env.update(env)
        self.timeout = timeout
        try:
            argv = shlex.split(command)
        except ValueError as exc:
            raise McpError(f"comando MCP inválido: {exc}") from None
        if not argv:
            raise McpError("nenhum servidor MCP configurado (comando vazio).")
        if not (timeout and timeout > 0) or timeout != timeout or timeout == float("inf"):
            raise McpError(f"timeout MCP inválido: {timeout!r}")
        try:
            self.proc = subprocess.Popen(
                argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                stderr=subprocess.PIPE, text=True, env=full_env)
        except OSError as exc:
            raise McpError(f"não consegui iniciar o servidor MCP {argv[0]!r}: {exc}") from None
        # stderr nunca lido trava o servidor quando o pipe enche: drena.
        self._stderr_thread = threading.Thread(
            target=lambda: [None for _ in self.proc.stderr], daemon=True)
        self._stderr_thread.start()
        self._id = 0
        self._inbox: "queue.Queue" = queue.Queue()
        self._reader = threading.Thread(target=self._pump, daemon=True)
        self._reader.start()
        try:
            self.server_info = self.call("initialize", {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {},
                "clientInfo": {"name": "mcplive-applets", "version": "0.1.0"},
            })
            self._send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        except Exception:
            self.close()
            raise

    # -- transporte ------------------------------------------------------
    def _pump(self):
        for line in self.proc.stdout:
            line = line.strip()
            if not line:
                continue
            try:
                self._inbox.put(json.loads(line))
            except json.JSONDecodeError:
                continue  # ruído fora do protocolo não derruba o cliente
        self._inbox.put(None)  # EOF

    def _send(self, msg: dict):
        try:
            self.proc.stdin.write(json.dumps(msg, allow_nan=False) + "\n")
            self.proc.stdin.flush()
        except (OSError, ValueError) as exc:
            raise McpError(f"falha ao falar com o servidor MCP: {exc}") from None

    def call(self, method: str, params: Optional[dict] = None):
        self._id += 1
        my_id = self._id
        self._send({"jsonrpc": "2.0", "id": my_id, "method": method,
                    "params": params or {}})
        deadline = time.monotonic() + self.timeout  # total, não por linha
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise McpError(
                    f"timeout de {self.timeout:g}s esperando resposta de {method}.")
            try:
                msg = self._inbox.get(timeout=remaining)
            except queue.Empty:
                raise McpError(
                    f"timeout de {self.timeout:g}s esperando resposta de {method}.") from None
            if msg is None:
                raise McpError(f"servidor MCP encerrou durante {method} (EOF).")
            if not isinstance(msg, dict):
                continue  # linha JSON não-objeto não derruba o cliente
            if msg.get("id") == my_id:
                if "error" in msg:
                    err = msg["error"] or {}
                    raise McpError(f"{method}: {err.get('message', err) if isinstance(err, dict) else err}")
                return msg.get("result", {})
            if "method" in msg and "id" in msg:
                # Pedido do servidor (sampling/elicitation/...): applets sem
                # IA não atendem; responde erro em vez de travar o servidor.
                if msg["method"] == "ping":
                    self._send({"jsonrpc": "2.0", "id": msg["id"], "result": {}})
                else:
                    self._send({"jsonrpc": "2.0", "id": msg["id"], "error": {
                        "code": -32601,
                        "message": f"cliente de applets não suporta {msg['method']}"}})
            # notificações (sem id) são ignoradas

    # -- tools -----------------------------------------------------------
    def list_tools(self) -> list:
        return self.call("tools/list").get("tools", [])

    def call_tool(self, name: str, arguments: Optional[dict] = None) -> dict:
        result = self.call("tools/call", {"name": name, "arguments": arguments or {}})
        if not isinstance(result, dict):
            raise McpError(f"tool {name}: resultado não-objeto do servidor MCP.")
        if result.get("isError"):
            text = ""
            for item in result.get("content", []) if isinstance(result.get("content"), list) else []:
                if isinstance(item, dict) and item.get("type") == "text":
                    text = item.get("text", "")
                    break
            raise McpError(f"tool {name} falhou: {text or result}")
        return result.get("structuredContent") or result

    def close(self):
        try:
            if self.proc.stdin:
                self.proc.stdin.close()
        except Exception:
            pass
        try:
            self.proc.wait(timeout=3)
        except Exception:
            try:
                self.proc.kill()
                self.proc.wait(timeout=3)
            except Exception:
                pass
        for stream in (self.proc.stdout, self.proc.stderr):
            try:
                if stream:
                    stream.close()
            except Exception:
                pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
