#!/usr/bin/env python3
"""Fake `<app>-cli mcp` for A24 i18n/unicode tests.

tools/list advertises a deliberately mixed tool set (CJK, NFC/NFD accents,
RTL Arabic, emoji, bidi-override, space, overlong, empty). tools/call logs
the exact name+arguments received to $FAKE_LOG and echoes the name back.
Special tool names produce unicode error paths. FAKE_MODE=stderr-* makes
the server spew unicode stderr and die during initialize.
"""
import json, os, sys

LOG = os.environ.get("FAKE_LOG", "")
MODE = os.environ.get("FAKE_MODE", "")

TOOLS = [
    {"name": "adjust", "description": "Adjust image"},
    {"name": "中文工具", "description": "CJK tool name"},
    {"name": "caf\u00e9_tool", "description": "NFC accented"},
    {"name": "cafe\u0301_tool", "description": "NFD combining accent"},
    {"name": "أداة_عربية", "description": "RTL Arabic"},
    {"name": "emoji🎨tool", "description": "emoji in name"},
    {"name": "bad\u202etool", "description": "bidi override in name"},
    {"name": "tool name", "description": "space in name"},
    {"name": "x" * 300, "description": "overlong name"},
    {"name": "", "description": "empty name"},
    {"name": "err-unicode"},
    {"name": "iserr-unicode"},
    {"name": "lone-surrogate"},
    {"name": "invalid-utf8"},
    {"name": "desc-surrogate", "description": "bad \ud800 desc"},
]

def send(obj):
    # Raw UTF-8 on the wire, except lone surrogates which can only be
    # represented as JSON escapes (that is the hostile case under test).
    text = json.dumps(obj, ensure_ascii=False).replace("\ud800", "\\ud800")
    sys.stdout.buffer.write(text.encode("utf-8") + b"\n")
    sys.stdout.buffer.flush()

def send_raw(raw: bytes):
    sys.stdout.buffer.write(raw + b"\n")
    sys.stdout.buffer.flush()

for line in sys.stdin:
    try:
        msg = json.loads(line)
    except Exception:
        continue
    if "id" not in msg:
        continue
    method = msg.get("method")
    if MODE.startswith("stderr-") and method == "initialize":
        if MODE == "stderr-cjk":
            sys.stderr.write("あ" * 6000 + "xy")
        elif MODE == "stderr-emoji":
            sys.stderr.write("🎨" * 401 + "x")
        elif MODE == "stderr-combining":
            sys.stderr.write("e\u0301" * 400 + "x")
        elif MODE == "stderr-bidi":
            sys.stderr.write("مرحبا\u202eevil🎨\n")
        sys.stderr.flush()
        sys.exit(3)
    if method == "initialize":
        result = {"protocolVersion": "2025-06-18",
                  "serverInfo": {"name": "fake-i18n"}}
    elif method == "tools/list":
        result = {"tools": TOOLS}
    elif method == "tools/call":
        name = msg.get("params", {}).get("name")
        arguments = msg.get("params", {}).get("arguments", {})
        if LOG:
            with open(LOG, "a", encoding="utf-8") as fh:
                fh.write(json.dumps({"name": name, "arguments": arguments},
                                    ensure_ascii=False) + "\n")
        if name == "err-unicode":
            send({"jsonrpc": "2.0", "id": msg["id"], "error": {
                "code": -32602,
                "message": "错误：ファイルが見つかりません مرحبا 🎨"}})
            continue
        if name == "iserr-unicode":
            result = {"isError": True, "content": [
                {"type": "text", "text": "실패: 写真🎨 مرحبا"}]}
        elif name == "lone-surrogate":
            # Raw line: JSON escape for an unpaired surrogate in the
            # error message, as a buggy/hostile app could emit.
            send_raw(b'{"jsonrpc":"2.0","id":%d,"error":{"code":-1,'
                     b'"message":"bad \\ud800 name"}}' % msg["id"])
            continue
        elif name == "invalid-utf8":
            send_raw(b'{"jsonrpc":"2.0","id":%d,"result":{"content":'
                     b'[{"type":"text","text":"caf\xc3\x28"}]}}' % msg["id"])
            continue
        else:
            result = {"content": [{"type": "text", "text": f"called {name}"}],
                      "echoArguments": arguments}
    else:
        send({"jsonrpc": "2.0", "id": msg["id"], "error": {
            "code": -32601, "message": "unknown method"}})
        continue
    send({"jsonrpc": "2.0", "id": msg["id"], "result": result})
