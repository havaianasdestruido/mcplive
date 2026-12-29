#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Hostile-argument fuzzer for mcplive MCP tools (Phase 7).

Reads tools/list from the server under test, then for every declared
property generates schema-hostile mutations (type swaps, giant strings,
path traversal, negative/huge frames, invalid enums, deep nesting,
oversized arrays, non-finite numbers) and sends them via tools/call.

Pass criteria (default): the server answers every request with valid
JSON-RPC, matching id, bounded response size, and is still alive at
the end. Accepted hostile values are reported, not failed -- handlers
may legitimately re-check. With --strict, accepted hostile values in
the must-reject classes (type swap, invalid enum, out-of-range number,
oversized string/array) fail the run; use it against the real server,
whose toolregistry validation should reject all of those.

Usage:
  fuzz_args.py [--strict] [--seed N] [--max-cases N] -- <server cmd...>
Default server: tests/mcp/mock_server.py next to this file.
"""
import argparse
import json
import os
import random
import subprocess
import sys

MAX_RESPONSE_BYTES = 2_000_000
MUST_REJECT = {"type-swap", "bad-enum", "out-of-range", "huge-string",
               "huge-array", "non-finite", "huge-int"}


def hostile_values(prop, schema, rng):
    """Yield (class, value) hostile mutations for one property schema."""
    ptype = schema.get("type")
    if isinstance(ptype, list):
        ptype = ptype[0] if ptype else None
    # Type swaps apply to every typed property.
    swaps = {"string": [12345, True, None, ["x"], {"x": 1}],
             "integer": ["7", 1.5, True, None, [7], {"v": 7}],
             "number": ["1.5", True, None, [1.5]],
             "boolean": ["true", 1, 0, None, [True]],
             "array": ["x", 7, None, {"0": "x"}],
             "object": ["x", 7, None, [1, 2]]}
    for v in swaps.get(ptype, []):
        yield "type-swap", v
    if schema.get("enum"):
        yield "bad-enum", "__not_a_valid_enum_value__"
        yield "bad-enum", ""
        yield "bad-enum", 0
    if ptype == "string":
        yield "huge-string", "A" * 500_000
        yield "nul-string", "abc\x00def"
        yield "control-string", "\x01\x02\x1b[31mred\x1b[0m"
        if any(k in prop for k in ("path", "file", "dir", "output", "input")):
            for p in ("../../etc/passwd", "/etc/passwd", "~/.ssh/id_rsa",
                      "a/../../b", "C:\\Windows\\win.ini", "file:///etc/passwd",
                      "\\\\server\\share\\x", "x" * 5000):
                yield "path-traversal", p
        if prop.endswith("_id") or prop == "id":
            yield "bad-id", "clip:not-a-uuid"
            yield "bad-id", ""
            yield "bad-id", "x" * 10_000
    if ptype in ("integer", "number"):
        for v in (-1, -2_147_483_648, 2_147_483_647, 2_147_483_648,
                  10**18, -(10**18)):
            yield "huge-int" if abs(v) > 2_147_483_647 else "out-of-range", v
        if "minimum" in schema:
            yield "out-of-range", schema["minimum"] - 1
        if "maximum" in schema:
            yield "out-of-range", schema["maximum"] + 1
        yield "non-finite", float("inf")  # serialized as 1e999 below
    if ptype == "array":
        yield "huge-array", ["x"] * 50_000
        yield "nested-array", [[[[[["deep"]]]]]]
        item = schema.get("items", {})
        if isinstance(item, dict) and item.get("type") == "string":
            yield "type-swap", [123, None, True]
    if ptype == "object":
        deep = cur = {}
        for _ in range(200):
            cur["a"] = {}
            cur = cur["a"]
        yield "deep-nesting", deep
        yield "huge-object", {f"k{i}": i for i in range(20_000)}


def benign_value(schema):
    if schema.get("enum"):
        return schema["enum"][0]
    return {"string": "x", "integer": 0, "number": 0, "boolean": False,
            "array": [], "object": {}}.get(schema.get("type"), None)


class Client:
    def __init__(self, cmd):
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL)
        self.next_id = 0

    def send_raw(self, line):
        self.proc.stdin.write(line + b"\n")
        self.proc.stdin.flush()

    def call(self, method, params):
        self.next_id += 1
        rid = self.next_id
        msg = {"jsonrpc": "2.0", "id": rid, "method": method, "params": params}
        # json can't emit inf portably; 1e999 parses to inf in Qt/Python.
        raw = json.dumps(msg).replace("Infinity", "1e999").encode()
        self.send_raw(raw)
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError(f"server EOF awaiting id {rid}")
            if len(line) > MAX_RESPONSE_BYTES:
                raise RuntimeError(f"response for id {rid} is {len(line)} bytes")
            resp = json.loads(line)
            if resp.get("id") == rid:
                return resp
            # notifications / other ids: keep reading

    def notify(self, method, params=None):
        self.send_raw(json.dumps({"jsonrpc": "2.0", "method": method,
                                   "params": params or {}}).encode())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--max-cases", type=int, default=800)
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    cmd = args.cmd[1:] if args.cmd[:1] == ["--"] else args.cmd
    if not cmd:
        cmd = [sys.executable, os.path.join(os.path.dirname(
            os.path.abspath(__file__)), "mock_server.py")]
    rng = random.Random(args.seed)
    client = Client(cmd)
    client.call("initialize", {"protocolVersion": "2025-11-25",
                               "capabilities": {},
                               "clientInfo": {"name": "fuzz-args", "version": "0"}})
    client.notify("notifications/initialized")

    tools, cursor = [], None
    while True:
        params = {"cursor": cursor} if cursor else {}
        page = client.call("tools/list", params)["result"]
        tools += page.get("tools", [])
        cursor = page.get("nextCursor")
        if not cursor:
            break

    cases = []
    for tool in tools:
        schema = tool.get("inputSchema", {})
        props = schema.get("properties", {})
        base = {p: benign_value(s) for p, s in props.items()
                if p in schema.get("required", [])}
        for prop, pschema in props.items():
            if not isinstance(pschema, dict):
                continue
            for cls, value in hostile_values(prop, pschema, rng):
                mutated = dict(base)
                mutated[prop] = value
                cases.append((tool["name"], prop, cls, mutated))
        # Whole-arguments hostility: unknown fields, missing required.
        cases.append((tool["name"], "(root)", "unknown-field",
                      dict(base, __hostile_unknown__="x" * 1000)))
        if schema.get("required"):
            cases.append((tool["name"], "(root)", "missing-required", {}))
    rng.shuffle(cases)
    cases = cases[:args.max_cases]

    accepted, rejected, failures = [], 0, []
    for name, prop, cls, arguments in cases:
        try:
            resp = client.call("tools/call",
                               {"name": name, "arguments": arguments})
        except Exception as exc:  # crash / EOF / oversized / bad JSON
            failures.append(f"{name}.{prop} [{cls}]: {exc}")
            break
        result = resp.get("result", {})
        if "error" in resp or result.get("isError"):
            rejected += 1
        else:
            accepted.append(f"{name}.{prop} [{cls}]")
            if args.strict and cls in MUST_REJECT:
                failures.append(f"accepted hostile {name}.{prop} [{cls}]")

    alive = client.proc.poll() is None
    if alive:
        try:
            client.call("ping", {})
        except Exception as exc:
            failures.append(f"server not answering ping at end: {exc}")
            alive = False
    else:
        failures.append("server process exited during fuzzing")
    client.proc.kill()

    print(f"tools={len(tools)} cases={len(cases)} rejected={rejected} "
          f"accepted={len(accepted)} alive={alive}")
    for entry in accepted[:40]:
        print(f"  accepted: {entry}")
    if len(accepted) > 40:
        print(f"  ... and {len(accepted) - 40} more accepted")
    for failure in failures:
        print(f"FAIL: {failure}")
    print("fuzz_args:", "FAIL" if failures else "PASS",
          "(strict)" if args.strict else "(crash-safety)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
