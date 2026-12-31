#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""JSON-RPC input fuzzing for the mcplive MCP stdio server (Phase 7).

Feeds malformed NDJSON lines to a server command and checks invariants
that must hold no matter what a client (or an attacker who can write to
the pipe/socket) sends:

  I1  The server never crashes or exits because of one bad line; it
      stays alive and answers the next well-formed request.
  I2  Stdout purity: every line written to stdout is a single valid
      JSON-RPC 2.0 message (object, "jsonrpc" == "2.0").
  I3  Unparseable input -> exactly one error response, code -32700,
      id null. Valid JSON that is not a request object (array/batch,
      scalar) -> -32600, id null. Structurally invalid request
      (wrong/missing jsonrpc, non-string method, invalid id type)
      -> -32600, echoing the id only when it is a valid string/number.
  I4  Unknown method -> -32601 with the request id echoed exactly
      (string, integer, float, negative, huge, unicode ids alike).
  I5  Notifications (no id, well-formed) are never answered -- not
      even unknown ones. A malformed "notification" (bad jsonrpc /
      method) is answered with -32600, because it cannot be told
      apart from a malformed request (see Server::handleMessage).
  I6  Params of the wrong type (array/scalar) -> -32602, never a
      crash and never a silent success.
  I7  Oversized / deeply nested / extreme-number input is rejected
      or handled, never a hang: every case has a response deadline.
  I8  Duplicate keys, escaped unicode, control characters and other
      JSON edge cases follow the JSON parser, not ad-hoc string code.

Usage:
  python3 tests/mcp/fuzz_jsonrpc.py                 # against the mock
  python3 tests/mcp/fuzz_jsonrpc.py -- <server cmd> # against the binary,
        e.g. -- ~/workspace/mcplive-build/mcp-server.sh
  python3 tests/mcp/fuzz_jsonrpc.py --random 500 --seed 42
        # plus seeded random mutations of a valid request

Exit code 0 = all invariants held, 1 = violation (details printed),
2 = server could not be started / died during setup.

Note on batches: JSON-RPC 2.0 allows batch arrays, MCP does not.
mcplive answers a batch with a single -32600 (id null); this fuzzer
pins that behaviour so it cannot regress into a crash or silence.

Python 3 standard library only.
"""

import argparse
import json
import queue
import random
import shlex
import subprocess
import sys
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESPONSE_TIMEOUT = 30.0   # per case; generous for a loaded build box
SILENCE_WINDOW = 0.25    # how long to wait for a forbidden response

# Each case: (name, raw_line, expectation)
# expectation: ("error", code, expected_id)  exactly one error response
#              ("result", expected_id)      exactly one result response
#              ("any", expected_id)         exactly one response, either
#              ("none",)                    no response at all
#              ("atmost_one_error",)        0 or 1 error responses
#                                            (parser-dependent edge)
CASES = [
    # --- unparseable / not JSON at all -> -32700, id null (I3) ---
    ("garbage text", "hello server", ("error", -32700, None)),
    ("truncated object", '{"jsonrpc":"2.0","id":1,"method":"pin', ("error", -32700, None)),
    ("truncated string", '{"jsonrpc":"2.0', ("error", -32700, None)),
    ("single quotes", "{'jsonrpc':'2.0','id':1,'method':'ping'}", ("error", -32700, None)),
    ("trailing comma", '{"jsonrpc":"2.0","id":1,"method":"ping",}', ("error", -32700, None)),
    ("trailing garbage", '{"jsonrpc":"2.0","id":1,"method":"ping"}xyz', ("error", -32700, None)),
    ("two objects one line", '{"jsonrpc":"2.0","id":1,"method":"ping"}{"jsonrpc":"2.0","id":2,"method":"ping"}', ("error", -32700, None)),
    ("NaN literal", '{"jsonrpc":"2.0","id":NaN,"method":"ping"}', ("error", -32700, None)),
    ("Infinity literal", '{"jsonrpc":"2.0","id":Infinity,"method":"ping"}', ("error", -32700, None)),
    ("leading BOM-ish junk", "\xef\xbb\xbf{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}", ("atmost_one_error",)),
    ("control char in string", '{"jsonrpc":"2.0","id":1,"method":"pin\x01g"}', ("error", -32601, 1)),  # Qt JSON is lenient: parses, unknown method
    ("unescaped newline impossible", '{"jsonrpc":"2.0","id":1,"method":"ping","params":{"x":"a', ("error", -32700, None)),
    ("lone surrogate escape", '{"jsonrpc":"2.0","id":"\\ud800","method":"ping"}', ("atmost_one_any",)),
    ("bad unicode escape", '{"jsonrpc":"2.0","id":1,"method":"\\u00zz"}', ("error", -32700, None)),
    ("huge exponent", '{"jsonrpc":"2.0","id":1e9999,"method":"ping"}', ("atmost_one_any",)),
    ("deep nesting 500", "[" * 500 + "]" * 500, ("atmost_one_error",)),
    ("deep nesting in params", '{"jsonrpc":"2.0","id":7,"method":"ping","params":{"a":' + '{"a":' * 200 + "1" + "}" * 200 + "}}", ("atmost_one_any",)),

    # --- valid JSON, not a request object -> -32600, id null (I3) ---
    ("batch of two", '[{"jsonrpc":"2.0","id":1,"method":"ping"},{"jsonrpc":"2.0","id":2,"method":"ping"}]', ("error", -32600, None)),
    ("empty batch", "[]", ("error", -32600, None)),
    ("batch with garbage", '[1,"x",null]', ("error", -32600, None)),
    ("bare number", "42", ("error", -32600, None)),
    ("bare string", '"ping"', ("error", -32600, None)),
    ("bare null", "null", ("error", -32600, None)),
    ("bare true", "true", ("error", -32600, None)),
    ("empty object", "{}", ("error", -32600, None)),

    # --- structurally invalid request -> -32600 (I3) ---
    ("missing jsonrpc", '{"id":1,"method":"ping"}', ("error", -32600, 1)),
    ("jsonrpc 1.0", '{"jsonrpc":"1.0","id":1,"method":"ping"}', ("error", -32600, 1)),
    ("jsonrpc number", '{"jsonrpc":2.0,"id":1,"method":"ping"}', ("error", -32600, 1)),
    ("jsonrpc null", '{"jsonrpc":null,"id":1,"method":"ping"}', ("error", -32600, 1)),
    ("missing method", '{"jsonrpc":"2.0","id":1}', ("atmost_one_error",)),  # may be read as a stray response; never answered or -32600
    ("method number", '{"jsonrpc":"2.0","id":1,"method":42}', ("error", -32600, 1)),
    ("method null", '{"jsonrpc":"2.0","id":1,"method":null}', ("error", -32600, 1)),
    ("method empty", '{"jsonrpc":"2.0","id":1,"method":""}', ("error", -32600, 1)),
    ("method array", '{"jsonrpc":"2.0","id":1,"method":["ping"]}', ("error", -32600, 1)),
    ("id object", '{"jsonrpc":"2.0","id":{"x":1},"method":"ping"}', ("error", -32600, None)),
    ("id array", '{"jsonrpc":"2.0","id":[1],"method":"ping"}', ("error", -32600, None)),
    ("id bool", '{"jsonrpc":"2.0","id":true,"method":"ping"}', ("error", -32600, None)),
    ("id null with method", '{"jsonrpc":"2.0","id":null,"method":"no/such"}', ("atmost_one_error",)),

    # --- exotic but valid ids: echo exactly (I4) ---
    ("id zero", '{"jsonrpc":"2.0","id":0,"method":"no/such"}', ("error", -32601, 0)),
    ("id negative", '{"jsonrpc":"2.0","id":-17,"method":"no/such"}', ("error", -32601, -17)),
    # MCP ids are integers; fractional / >2^53-1 ids cannot be echoed or
    # correlated faithfully and are invalid requests (id null).
    ("id float", '{"jsonrpc":"2.0","id":1.5,"method":"no/such"}', ("error", -32600, None)),
    ("id huge int", '{"jsonrpc":"2.0","id":9007199254740993,"method":"no/such"}', ("error", -32600, None)),
    ("id string unicode", '{"jsonrpc":"2.0","id":"pato-\\u00e9-\\ud83e\\udd86","method":"no/such"}', ("error", -32601, "pato-é-🦆")),
    ("id empty string", '{"jsonrpc":"2.0","id":"","method":"no/such"}', ("error", -32601, "")),
    ("id long string", '{"jsonrpc":"2.0","id":"' + "x" * 4096 + '","method":"no/such"}', ("error", -32601, "x" * 4096)),

    # --- unknown / odd methods -> -32601 (I4) ---
    ("unknown method", '{"jsonrpc":"2.0","id":9,"method":"does/not/exist"}', ("error", -32601, 9)),
    ("method with spaces", '{"jsonrpc":"2.0","id":9,"method":" tools/list "}', ("error", -32601, 9)),
    ("method case", '{"jsonrpc":"2.0","id":9,"method":"Tools/List"}', ("error", -32601, 9)),
    ("method unicode", '{"jsonrpc":"2.0","id":9,"method":"t\\u00f6ols/list"}', ("error", -32601, 9)),
    ("method very long", '{"jsonrpc":"2.0","id":9,"method":"' + "a/" * 2048 + '"}', ("error", -32601, 9)),
    ("rpc dot method", '{"jsonrpc":"2.0","id":9,"method":"rpc.discover"}', ("error", -32601, 9)),

    # --- params wrong type -> -32602 (I6) ---
    ("params array", '{"jsonrpc":"2.0","id":3,"method":"tools/list","params":[1,2]}', ("error", -32602, 3)),
    ("params string", '{"jsonrpc":"2.0","id":3,"method":"tools/list","params":"x"}', ("error", -32602, 3)),
    ("params number", '{"jsonrpc":"2.0","id":3,"method":"tools/list","params":42}', ("error", -32602, 3)),
    ("params bool", '{"jsonrpc":"2.0","id":3,"method":"tools/list","params":true}', ("error", -32602, 3)),
    ("params null", '{"jsonrpc":"2.0","id":3,"method":"tools/list","params":null}', ("error", -32602, 3)),
    ("tools/call no params", '{"jsonrpc":"2.0","id":3,"method":"tools/call"}', ("error", -32602, 3)),
    ("tools/call name number", '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":42,"arguments":{}}}', ("error", -32602, 3)),
    ("tools/call arguments array", '{"jsonrpc":"2.0","id":3,"method":"tools/call","params":{"name":"app_status","arguments":[]}}', ("atmost_one_error",)),
    ("initialize params array", '{"jsonrpc":"2.0","id":3,"method":"initialize","params":[]}', ("error", -32602, 3)),

    # --- notifications: silence (I5) ---
    ("notification initialized", '{"jsonrpc":"2.0","method":"notifications/initialized"}', ("none",)),
    ("notification unknown", '{"jsonrpc":"2.0","method":"notifications/whatever","params":{"x":1}}', ("none",)),
    ("notification cancelled bogus id", '{"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":{"nested":true},"reason":42}}', ("none",)),
    ("request-shaped no id", '{"jsonrpc":"2.0","method":"tools/list","params":{}}', ("none",)),
    ("malformed notification bad jsonrpc", '{"jsonrpc":"1.0","method":"notifications/initialized"}', ("error", -32600, None)),
    ("malformed notification method number", '{"jsonrpc":"2.0","method":42}', ("error", -32600, None)),

    # --- stray responses from the client: never answered (I5) ---
    ("stray result", '{"jsonrpc":"2.0","id":"elicitation-99","result":{"action":"accept"}}', ("none",)),
    ("stray error", '{"jsonrpc":"2.0","id":12345,"error":{"code":-1,"message":"x"}}', ("none",)),
    ("result and error both", '{"jsonrpc":"2.0","id":12346,"result":{},"error":{"code":-1,"message":"x"}}', ("atmost_one_error",)),

    # --- duplicate keys / escapes follow the parser (I8) ---
    ("duplicate method key", '{"jsonrpc":"2.0","id":5,"method":"no/such","method":"ping"}', ("any", 5)),
    ("duplicate id key", '{"jsonrpc":"2.0","id":5,"id":6,"method":"no/such"}', ("atmost_one_error",)),
    ("escaped slash method", '{"jsonrpc":"2.0","id":5,"method":"tools\\/list"}', ("any", 5)),
    ("extra fields everywhere", '{"jsonrpc":"2.0","id":5,"method":"no/such","extra":{"deep":[1,{"x":"y"}]},"params":{"_meta":{"a":1}}}', ("error", -32601, 5)),

    # --- whitespace / framing ---
    ("leading spaces", '   {"jsonrpc":"2.0","id":8,"method":"no/such"}', ("error", -32601, 8)),
    ("trailing spaces", '{"jsonrpc":"2.0","id":8,"method":"no/such"}   ', ("error", -32601, 8)),
    ("tabs inside", '{\t"jsonrpc":\t"2.0",\t"id":\t8,\t"method":\t"no/such"}', ("error", -32601, 8)),
    ("blank line", "", ("none",)),
    ("spaces only line", "     ", ("none",)),
]

VALID_REQUEST = {"jsonrpc": "2.0", "id": 4242, "method": "tools/list", "params": {}}


def mutate(rng, base):
    """One seeded random corruption of a valid request line."""
    line = json.dumps(base)
    kind = rng.randrange(8)
    if kind == 0 and line:  # truncate
        return line[: rng.randrange(len(line))]
    if kind == 1:  # flip a character
        i = rng.randrange(len(line))
        return line[:i] + rng.choice('{}[]",:0123456789truefalsn\\') + line[i + 1:]
    if kind == 2:  # delete a span
        i = rng.randrange(len(line))
        return line[:i] + line[i + rng.randrange(1, 12):]
    if kind == 3:  # duplicate a span
        i = rng.randrange(len(line))
        return line[:i] + line[i:i + rng.randrange(1, 20)] + line[i:]
    if kind == 4:  # random bytes-ish text
        return "".join(rng.choice('{}[]",: abcdef0123\\') for _ in range(rng.randrange(1, 80)))
    if kind == 5:  # type-swap a field
        obj = dict(base)
        obj[rng.choice(list(obj))] = rng.choice([None, True, 3.14, [], {}, "x", -1])
        return json.dumps(obj)
    if kind == 6:  # wrap in array / nest
        return "[" * rng.randrange(1, 5) + line + "]" * rng.randrange(1, 5)
    # extreme numbers
    obj = dict(base)
    obj["id"] = rng.choice([1e308, -1e308, 2**63, -(2**63), 0.1 + 0.2])
    return json.dumps(obj)


class Server:
    def __init__(self, cmd):
        self.proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.lines = queue.Queue()
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line.rstrip("\n"))
        self.lines.put(None)  # EOF marker

    def send_raw(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def collect(self, window):
        """All stdout lines arriving within `window` seconds."""
        out = []
        try:
            first = self.lines.get(timeout=window)
        except queue.Empty:
            return out
        if first is None:
            raise EOFError("server closed stdout")
        out.append(first)
        while True:  # drain anything already queued (batch replies etc.)
            try:
                nxt = self.lines.get(timeout=0.05)
            except queue.Empty:
                return out
            if nxt is None:
                raise EOFError("server closed stdout")
            out.append(nxt)

    def alive(self):
        return self.proc.poll() is None

    def close(self):
        try:
            self.proc.stdin.close()
        except (BrokenPipeError, OSError):
            pass
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def check_response_shape(raw):
    """I2: one stdout line == one JSON-RPC 2.0 message. Returns dict."""
    msg = json.loads(raw)  # raises on pollution
    assert isinstance(msg, dict), "stdout line is not a JSON object"
    assert msg.get("jsonrpc") == "2.0", "stdout line lacks jsonrpc 2.0"
    assert ("result" in msg) != ("error" in msg) or "method" in msg, \
        "response must carry exactly one of result/error"
    if "error" in msg:
        err = msg["error"]
        assert isinstance(err, dict), "error is not an object"
        assert isinstance(err.get("code"), int), "error.code not int"
        assert isinstance(err.get("message"), str), "error.message not str"
    return msg


def run_case(server, name, raw, expect):
    """Returns None on pass, failure description otherwise."""
    server.send_raw(raw)
    kind = expect[0]
    window = SILENCE_WINDOW if kind in ("none", "atmost_one_error", "atmost_one_any") else RESPONSE_TIMEOUT
    try:
        lines = server.collect(window)
    except EOFError:
        return "server closed stdout (crash/exit) on this input"
    if not server.alive():
        return "server process died on this input"
    try:
        msgs = [check_response_shape(line) for line in lines]
    except (json.JSONDecodeError, AssertionError) as exc:
        return f"stdout purity violated: {exc} (lines={lines!r:.200})"
    # Server-initiated requests/notifications are not answers; ignore
    # them for counting but they were shape-checked above.
    answers = [m for m in msgs if "method" not in m]
    if kind == "none":
        if answers:
            return f"expected silence, got {answers!r:.200}"
        return None
    if kind == "atmost_one_any":
        if len(answers) > 1:
            return f"expected at most one response, got {len(answers)}"
        return None
    if kind == "atmost_one_error":
        if len(answers) > 1:
            return f"expected at most one response, got {len(answers)}"
        if answers and "error" not in answers[0]:
            return f"expected error or silence, got {answers[0]!r:.200}"
        return None
    if len(answers) != 1:
        return f"expected exactly one response, got {len(answers)}"
    msg = answers[0]
    if kind == "error":
        _, code, expected_id = expect
        if "error" not in msg:
            return f"expected error {code}, got result {msg!r:.200}"
        if msg["error"]["code"] != code:
            return f"expected error code {code}, got {msg['error']['code']}"
        if msg.get("id") != expected_id:
            return f"expected id {expected_id!r}, got {msg.get('id')!r}"
    elif kind == "result":
        if "result" not in msg:
            return f"expected result, got {msg!r:.200}"
        if msg.get("id") != expect[1]:
            return f"expected id {expect[1]!r}, got {msg.get('id')!r}"
    elif kind == "any":
        if msg.get("id") != expect[1]:
            return f"expected id {expect[1]!r}, got {msg.get('id')!r}"
    return None


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--random", type=int, default=0,
                        help="also run N seeded random mutations")
    parser.add_argument("--seed", type=int, default=20261229)
    parser.add_argument("server", nargs="*",
                        help="server command (default: the mock)")
    args = parser.parse_args(argv)
    cmd = args.server or [sys.executable, str(HERE / "mock_server.py")]
    print(f"fuzz_jsonrpc: server = {' '.join(cmd)}")

    server = Server(cmd)
    # Real servers require the initialize handshake before tools/list;
    # the mock tolerates it too. Drain the initialize response.
    server.send_raw(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize",
        "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                   "clientInfo": {"name": "fuzz", "version": "1"}}}))
    try:
        server.collect(RESPONSE_TIMEOUT)
    except EOFError:
        pass
    server.send_raw(json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}))
    failures = []
    total = 0
    try:
        # Baseline: a well-formed request must work before fuzzing.
        failure = run_case(server, "baseline tools/list",
                           json.dumps(VALID_REQUEST), ("result", 4242))
        if failure:
            print(f"SETUP FAILURE: baseline request failed: {failure}")
            return 2

        cases = list(CASES)
        if args.random:
            rng = random.Random(args.seed)
            for i in range(args.random):
                cases.append((f"random#{i} seed={args.seed}",
                              mutate(rng, VALID_REQUEST),
                              ("atmost_one_any",)))
        for name, raw, expect in cases:
            total += 1
            failure = run_case(server, name, raw, expect)
            if failure:
                failures.append((name, raw, failure))
                print(f"FAIL {name}: {failure}")
                print(f"     input: {raw!r:.240}")
                if not server.alive():
                    print("server is dead; stopping")
                    break
            # I1: after every case the server must still answer.
            if server.alive() and total % 25 == 0:
                failure = run_case(server, "liveness probe",
                                   json.dumps(VALID_REQUEST), ("result", 4242))
                if failure:
                    failures.append(("liveness probe", "", failure))
                    print(f"FAIL liveness probe after {name}: {failure}")
                    break
    finally:
        server.close()

    print(f"fuzz_jsonrpc: {total - len(failures)}/{total} cases held "
          f"all invariants ({len(failures)} failures)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
