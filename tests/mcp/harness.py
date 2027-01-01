#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Golden-case harness for an MCP stdio server (mcplive Phase 0+1).

Launches any MCP server command, speaks newline-delimited JSON-RPC 2.0
over its stdin/stdout, and replays the versioned cases in golden/*.json.

Two things are checked on every run, beyond the golden expectations:

1. Stdout purity. Every line the server writes to stdout must be a valid
   JSON-RPC 2.0 message. A single stray log line (qDebug, MLT warning,
   printf) is a hard failure: on stdio transport stdout *is* the
   protocol, and one non-JSON line desynchronises real MCP clients.
   Stderr is captured separately and never counts as pollution.

2. Id echo. Every response must carry the exact id of its request.

Golden matching is by subset, so cases pin the contract without
freezing incidental fields:

- dict: every expected key must be present and match recursively;
  extra actual keys are ignored.
- list: every expected element must subset-match a distinct actual
  element (contains semantics; extra actual elements are ignored, so
  adding a tool later does not break the tools/list case).
- scalar: exact equality (bool is not int).
- "$any": key present, any value. "$nonempty_string": str, len > 0.
  "$type:string|number|integer|boolean|object|array|null": type check.
  "$empty_array" / "$empty_object": exactly empty (a plain [] / {} in a
  case would subset-match anything, so emptiness needs its own matcher).
  "$contains:<text>": string containing <text>, case-insensitive (for
  actionable error messages that must name the offending argument).

Phase 3 steps: {"expect_notification": {...}} waits for a server
notification subset-matching the pattern (other messages are stashed
for later steps, so notification/response order does not matter);
{"expect_server_request": {...}, "respond": {"result": {...}}} waits
for a server->client request (elicitation/create), checks it, and
answers it with the request's id.

Python 3 standard library only. See README.md for usage.
"""

import argparse
import fnmatch
import json
import os
import queue
import shlex
import subprocess
import sys
import threading
import time
from collections import deque
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_GOLDEN_DIR = HERE / "golden"
EXPECT_NONE_WINDOW = 0.35  # seconds to wait for a forbidden response


# --------------------------------------------------------------------------
# Subset matching
# --------------------------------------------------------------------------

def _type_name(value):
    if value is None:
        return "null"
    if isinstance(value, bool):
        return "boolean"
    if isinstance(value, int):
        return "integer"
    if isinstance(value, float):
        return "number"
    if isinstance(value, str):
        return "string"
    if isinstance(value, list):
        return "array"
    if isinstance(value, dict):
        return "object"
    return type(value).__name__


def subset_mismatches(expected, actual, path="$"):
    """Return a list of human-readable mismatches (empty == match)."""
    if isinstance(expected, str) and expected.startswith("$"):
        if expected == "$any":
            return []
        if expected == "$nonempty_string":
            if isinstance(actual, str) and actual:
                return []
            return [f"{path}: expected non-empty string, got {actual!r}"]
        if expected == "$empty_array":
            if isinstance(actual, list) and not actual:
                return []
            return [f"{path}: expected empty array, got {actual!r}"]
        if expected == "$empty_object":
            if isinstance(actual, dict) and not actual:
                return []
            return [f"{path}: expected empty object, got {actual!r}"]
        if expected.startswith("$contains:"):
            needle = expected[len("$contains:"):]
            if isinstance(actual, str) and needle.lower() in actual.lower():
                return []
            return [f"{path}: expected string containing {needle!r}, got {actual!r}"]
        if expected.startswith("$type:"):
            want = expected[len("$type:"):]
            got = _type_name(actual)
            if want == "number" and got == "integer":
                return []
            if got == want:
                return []
            return [f"{path}: expected type {want}, got {got} ({actual!r})"]
        return [f"{path}: unknown matcher {expected!r}"]

    if isinstance(expected, dict):
        if not isinstance(actual, dict):
            return [f"{path}: expected object, got {_type_name(actual)} ({actual!r})"]
        problems = []
        for key, exp_value in expected.items():
            if key not in actual:
                problems.append(f"{path}.{key}: missing (expected {exp_value!r})")
            else:
                problems.extend(subset_mismatches(exp_value, actual[key], f"{path}.{key}"))
        return problems

    if isinstance(expected, list):
        if not isinstance(actual, list):
            return [f"{path}: expected array, got {_type_name(actual)} ({actual!r})"]
        problems = []
        used = set()
        for i, exp_item in enumerate(expected):
            found = None
            for j, act_item in enumerate(actual):
                if j in used:
                    continue
                if not subset_mismatches(exp_item, act_item, f"{path}[{i}]"):
                    found = j
                    break
            if found is None:
                problems.append(
                    f"{path}[{i}]: no actual element matches {exp_item!r} "
                    f"(actual: {actual!r})"
                )
            else:
                used.add(found)
        return problems

    # Scalars: exact, with bool distinct from int (True != 1 here).
    if type(expected) is not type(actual) and not (
        isinstance(expected, (int, float))
        and isinstance(actual, (int, float))
        and not isinstance(expected, bool)
        and not isinstance(actual, bool)
    ):
        return [f"{path}: expected {expected!r}, got {actual!r}"]
    if expected != actual:
        return [f"{path}: expected {expected!r}, got {actual!r}"]
    return []


# --------------------------------------------------------------------------
# Server process
# --------------------------------------------------------------------------

class ServerError(Exception):
    pass


class Server:
    """One MCP stdio server process, with stdout-purity enforcement."""

    def __init__(self, command, env_extra=None, cwd=None):
        self.command = command
        self.pollution = []  # lines on stdout that are not JSON-RPC
        self.stderr_lines = []
        self._queue = queue.Queue()
        self._pending = deque()  # messages read early (expect_none probe)
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        try:
            self.proc = subprocess.Popen(
                command,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
                env=env,
                cwd=cwd,
            )
        except OSError as exc:
            raise ServerError(f"could not launch {command!r}: {exc}") from exc
        self._stdout_thread = threading.Thread(target=self._read_stdout, daemon=True)
        self._stderr_thread = threading.Thread(target=self._read_stderr, daemon=True)
        self._stdout_thread.start()
        self._stderr_thread.start()

    def _read_stdout(self):
        try:
            for line in self.proc.stdout:
                self._queue.put(line)
        except ValueError:
            pass
        self._queue.put(None)  # EOF sentinel

    def _read_stderr(self):
        try:
            for line in self.proc.stderr:
                self.stderr_lines.append(line.rstrip("\n"))
        except ValueError:
            pass

    def send_raw(self, line):
        if self.proc.poll() is not None:
            raise ServerError(
                f"server exited (code {self.proc.returncode}) before request was sent"
            )
        try:
            self.proc.stdin.write(line + "\n")
            self.proc.stdin.flush()
        except (BrokenPipeError, ValueError) as exc:
            raise ServerError(f"could not write to server stdin: {exc}") from exc

    def send(self, message):
        self.send_raw(json.dumps(message, separators=(",", ":")))

    def _classify(self, raw_line):
        """Return parsed message, or None after recording pollution."""
        line = raw_line.rstrip("\r\n")
        if not line.strip():
            self.pollution.append("<blank line on stdout>")
            return None
        try:
            message = json.loads(line)
        except json.JSONDecodeError:
            self.pollution.append(line)
            return None
        if (
            not isinstance(message, dict)
            or message.get("jsonrpc") != "2.0"
            or ("id" not in message and "method" not in message)
        ):
            self.pollution.append(line)
            return None
        return message

    def recv(self, timeout):
        """Wait for the next valid JSON-RPC message.

        Pollution lines are recorded and skipped so one stray log line
        does not cascade into every later case; the run still fails.
        """
        if self._pending:
            return self._pending.popleft()
        deadline = time.monotonic() + timeout
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise ServerError(f"timed out after {timeout:.1f}s waiting for a response")
            try:
                raw = self._queue.get(timeout=remaining)
            except queue.Empty:
                raise ServerError(
                    f"timed out after {timeout:.1f}s waiting for a response"
                ) from None
            if raw is None:
                raise ServerError(
                    f"server closed stdout (exit code {self.proc.poll()}) "
                    "while a response was expected"
                )
            message = self._classify(raw)
            if message is not None:
                return message

    def recv_until(self, predicate, timeout):
        """Wait for a message matching predicate; stash the rest in
        _pending (in arrival order) for later recv() calls. Used for
        notifications / server requests whose order relative to the
        tool response is not pinned by the contract."""
        deadline = time.monotonic() + timeout
        stash = []
        try:
            while True:
                # Check already-stashed messages first.
                for index, message in enumerate(list(self._pending)):
                    if predicate(message):
                        del self._pending[index]
                        return message
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise ServerError(
                        f"timed out after {timeout:.1f}s waiting for a "
                        f"matching server message")
                try:
                    raw = self._queue.get(timeout=remaining)
                except queue.Empty:
                    raise ServerError(
                        f"timed out after {timeout:.1f}s waiting for a "
                        f"matching server message") from None
                if raw is None:
                    self._queue.put(None)
                    raise ServerError(
                        f"server closed stdout (exit code "
                        f"{self.proc.poll()}) while waiting for a "
                        f"matching server message")
                message = self._classify(raw)
                if message is None:
                    continue
                if predicate(message):
                    return message
                stash.append(message)
        finally:
            # Preserve arrival order ahead of anything already pending
            # that we did not consume... pending was checked first, so
            # stashed messages are newer: append them at the back.
            self._pending.extend(stash)

    def recv_none(self, window=EXPECT_NONE_WINDOW):
        """Assert the server stays silent. Returns the offending
        message if it answered anyway (stashed for the next recv)."""
        if self._pending:
            return self._pending[0]
        deadline = time.monotonic() + window
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            try:
                raw = self._queue.get(timeout=remaining)
            except queue.Empty:
                return None
            if raw is None:
                self._queue.put(None)
                return None
            message = self._classify(raw)
            if message is not None:
                self._pending.append(message)
                return message
            # Pollution during the silence window is already recorded;
            # keep waiting for an actual message until the window ends.

    def stop(self, timeout=10.0):
        """Close stdin; the server must exit on EOF. Returns exit code
        or None if it had to be killed."""
        try:
            if self.proc.stdin and not self.proc.stdin.closed:
                self.proc.stdin.close()
        except (BrokenPipeError, ValueError):
            pass
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            try:
                self.proc.wait(timeout=2.0)
            except subprocess.TimeoutExpired:
                pass
            return None


# --------------------------------------------------------------------------
# Case runner
# --------------------------------------------------------------------------

def load_cases(golden_dir, pattern=None):
    cases = []
    for path in sorted(Path(golden_dir).glob("*.json")):
        if pattern and not fnmatch.fnmatch(path.name, pattern):
            continue
        with open(path, encoding="utf-8") as handle:
            case = json.load(handle)
        case["_file"] = path.name
        cases.append(case)
    return cases


def _dig(obj, dotted):
    for part in dotted.split("."):
        if isinstance(obj, list) and part.isdigit():
            index = int(part)
            if index >= len(obj):
                return None
            obj = obj[index]
        elif isinstance(obj, dict) and part in obj:
            obj = obj[part]
        else:
            return None
    return obj


def _substitute(value, captures):
    """Replace "$capture:<name>" strings in a send payload with values
    captured from earlier responses in the same case (confirm_token
    flow: token issued by step N is spent by step N+1)."""
    if isinstance(value, str) and value.startswith("$capture:"):
        return captures.get(value[len("$capture:"):])
    if isinstance(value, dict):
        return {k: _substitute(v, captures) for k, v in value.items()}
    if isinstance(value, list):
        return [_substitute(v, captures) for v in value]
    return value


def run_case(server, case, default_timeout, verbose=False):
    """Run one case; return list of failure strings (empty == pass)."""
    failures = []
    captures = {}
    for index, step in enumerate(case.get("steps", []), start=1):
        label = step.get("note") or f"step {index}"
        timeout = step.get("timeout", default_timeout)
        if "expect_notification" in step or "expect_server_request" in step:
            pattern = step.get("expect_notification") or \
                step.get("expect_server_request")
            want_method = pattern.get("method")
            def _matches(message, _method=want_method):
                return message.get("method") == _method and \
                    not subset_mismatches(pattern, message)
            try:
                actual = server.recv_until(_matches, timeout)
            except ServerError as exc:
                failures.append(f"{label}: {exc}")
                break
            if verbose:
                print(f"    <- {json.dumps(actual)}")
            if "expect_server_request" in step:
                if "id" not in actual:
                    failures.append(
                        f"{label}: server request without id: "
                        f"{json.dumps(actual)}")
                    break
                reply = {"jsonrpc": "2.0", "id": actual["id"]}
                reply.update(step.get("respond", {"result": {}}))
                if verbose:
                    print(f"    -> {json.dumps(reply)}")
                try:
                    server.send(reply)
                except ServerError as exc:
                    failures.append(f"{label}: {exc}")
                    break
            continue
        try:
            if "send_raw" in step:
                if verbose:
                    print(f"    -> (raw) {step['send_raw']}")
                server.send_raw(step["send_raw"])
                sent = None
            else:
                sent = _substitute(step["send"], captures)
                if verbose:
                    print(f"    -> {json.dumps(sent)}")
                server.send(sent)
        except ServerError as exc:
            failures.append(f"{label}: {exc}")
            break

        if step.get("expect_none"):
            offender = server.recv_none()
            if offender is not None:
                failures.append(
                    f"{label}: expected no response, got {json.dumps(offender)}"
                )
            continue

        if "expect" not in step:
            continue
        try:
            actual = server.recv(timeout)
        except ServerError as exc:
            failures.append(f"{label}: {exc}")
            break
        if verbose:
            print(f"    <- {json.dumps(actual)}")

        # Id echo: the response must answer this exact request.
        if isinstance(sent, dict) and "id" in sent and actual.get("id") != sent["id"]:
            failures.append(
                f"{label}: id not echoed (sent {sent['id']!r}, "
                f"got {actual.get('id')!r}) in {json.dumps(actual)}"
            )
        # A response carries exactly one of result / error.
        if ("result" in actual) == ("error" in actual):
            failures.append(
                f"{label}: response must have exactly one of "
                f"result/error: {json.dumps(actual)}"
            )
        for problem in subset_mismatches(step["expect"], actual):
            failures.append(f"{label}: {problem} (full response: {json.dumps(actual)})")
        for cap_name, dotted in step.get("capture", {}).items():
            value = _dig(actual, dotted)
            if value is None:
                failures.append(f"{label}: capture {cap_name!r} found "
                                f"nothing at {dotted}")
            captures[cap_name] = value
    return failures


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if "--" in argv:
        split = argv.index("--")
        own_args, command = argv[:split], argv[split + 1:]
    else:
        own_args, command = argv, []

    parser = argparse.ArgumentParser(
        description="Golden-case harness for an MCP stdio server. "
        "Server command goes after --, or in $MCP_SERVER_CMD. "
        "With neither, the bundled mock server is used (self-test)."
    )
    parser.add_argument("--golden-dir", default=str(DEFAULT_GOLDEN_DIR),
                        help="directory with golden case JSON files")
    parser.add_argument("--case", metavar="GLOB",
                        help="only run cases whose file name matches GLOB")
    parser.add_argument("--timeout", type=float, default=5.0,
                        help="seconds to wait for each response (default 5)")
    parser.add_argument("--env", action="append", default=[], metavar="KEY=VAL",
                        help="extra environment for the server (repeatable)")
    parser.add_argument("--cwd", help="working directory for the server")
    parser.add_argument("--report-json", metavar="PATH",
                        help="also write a machine-readable report to PATH")
    parser.add_argument("--no-exit-check", action="store_true",
                        help="do not fail if the server ignores stdin EOF")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="echo every request/response")
    args = parser.parse_args(own_args)

    if not command:
        env_cmd = os.environ.get("MCP_SERVER_CMD", "").strip()
        if env_cmd:
            command = shlex.split(env_cmd)
        else:
            command = [sys.executable, str(HERE / "mock_server.py")]
            print("harness: no server command given, using bundled mock "
                  "(self-test)", file=sys.stderr)

    env_extra = {}
    for item in args.env:
        if "=" not in item:
            parser.error(f"--env expects KEY=VAL, got {item!r}")
        key, value = item.split("=", 1)
        env_extra[key] = value

    cases = load_cases(args.golden_dir, args.case)
    if not cases:
        print(f"harness: no cases found in {args.golden_dir}", file=sys.stderr)
        return 2

    print(f"harness: server = {shlex.join(command)}")
    print(f"harness: {len(cases)} case(s) from {args.golden_dir}")

    results = []
    server = None
    initialized = False
    try:
        for case in cases:
            name = case.get("name", case["_file"])
            if server is None or case.get("restart") or case.get("env"):
                if server is not None:
                    server.stop()
                initialized = False
                case_env = dict(env_extra)
                case_env.update(case.get("env", {}))
                try:
                    server = Server(command, env_extra=case_env, cwd=args.cwd)
                except ServerError as exc:
                    print(f"FAIL {name}: {exc}")
                    results.append({"case": name, "file": case["_file"],
                                    "failures": [str(exc)]})
                    server = None
                    continue
            # The server requires initialize before tools/list|call
            # (security hardening). Cases written before that gate do
            # not initialize after a restart; do the legacy handshake
            # for them unless the case initializes/discovers itself or
            # opts out with "no_auto_init": true.
            methods = [s.get("send", {}).get("method")
                       for s in case.get("steps", [])]
            if not initialized and not case.get("no_auto_init") \
                    and "initialize" not in methods \
                    and "server/discover" not in methods:
                try:
                    server.send({
                        "jsonrpc": "2.0", "id": "harness-init",
                        "method": "initialize",
                        "params": {
                            "protocolVersion": "2025-11-25",
                            "capabilities": {},
                            "clientInfo": {"name": "golden-harness",
                                           "version": "1"},
                        },
                    })
                    server.recv_until(
                        lambda m: m.get("id") == "harness-init",
                        args.timeout)
                    server.send({"jsonrpc": "2.0",
                                 "method": "notifications/initialized"})
                    initialized = True
                except ServerError as exc:
                    print(f"FAIL {name}: auto-initialize: {exc}")
                    results.append({"case": name, "file": case["_file"],
                                    "failures": [f"auto-initialize: {exc}"]})
                    server.stop()
                    server = None
                    continue
            if "initialize" in methods:
                initialized = True
            pollution_before = len(server.pollution)
            failures = run_case(server, case, args.timeout, args.verbose)
            new_pollution = server.pollution[pollution_before:]
            for line in new_pollution:
                failures.append(f"stdout pollution (not JSON-RPC): {line!r}")
            status = "PASS" if not failures else "FAIL"
            print(f"{status} {name} ({case['_file']})")
            for failure in failures:
                print(f"     {failure}")
            results.append({"case": name, "file": case["_file"],
                            "failures": failures})
    finally:
        exit_code = None
        stderr_tail = []
        if server is not None:
            stderr_tail = server.stderr_lines[-20:]
            exit_code = server.stop()
            # Pollution that arrived after the last case still counts.
            if server.pollution and all(
                not any("stdout pollution" in f for f in r["failures"])
                for r in results
            ):
                results.append({
                    "case": "stdout purity (trailing output)",
                    "file": None,
                    "failures": [f"stdout pollution (not JSON-RPC): {line!r}"
                                 for line in server.pollution],
                })
                print("FAIL stdout purity (trailing output)")
                for line in server.pollution:
                    print(f"     stdout pollution (not JSON-RPC): {line!r}")

    if not args.no_exit_check and server is not None and exit_code is None:
        print("FAIL server exit on EOF: still running after stdin closed, killed")
        results.append({"case": "server exit on EOF", "file": None,
                        "failures": ["server did not exit on stdin EOF"]})

    failed = [r for r in results if r["failures"]]
    print(f"harness: {len(results) - len(failed)}/{len(results)} passed")
    if failed and stderr_tail:
        print("harness: last server stderr lines:")
        for line in stderr_tail:
            print(f"  [stderr] {line}")

    if args.report_json:
        report = {
            "command": command,
            "passed": len(results) - len(failed),
            "total": len(results),
            "results": results,
        }
        with open(args.report_json, "w", encoding="utf-8") as handle:
            json.dump(report, handle, indent=2, ensure_ascii=False)
            handle.write("\n")

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
