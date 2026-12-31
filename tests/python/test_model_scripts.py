#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Fase 14 (a13): tests for the AI-model Python scripts.

Covers the download/deps failure modes the phase fixed, with no
network beyond a local HTTP server and no real whisper/transformers:
  - whisperquery download_model: fresh, resume via Range, server
    ignoring Range, 416-complete .part, hash mismatch quarantine,
    corrupt existing model, already-installed no-network, HTTPS gate
  - whisperquery tasks: verify ok/missing/corrupt, size unknown model,
    whisper_root XDG
  - seamlessquery: download failure exits 1, unknown task exits 1
  - checkpackages: --check, pip failure exits 1 with FAILED (install
    and upgrade), pip tmp folder honours XDG_CACHE_HOME

Run: python3 -m unittest discover -s tests/python -v
"""

import hashlib
import importlib.util
import os
import subprocess
import sys
import tempfile
import threading
import types
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
WHISPERQUERY = REPO / "data/scripts/whisper/whisperquery.py"
SEAMLESSQUERY = REPO / "data/scripts/whisper/seamlessquery.py"
CHECKPACKAGES = REPO / "data/scripts/checkpackages.py"

PAYLOAD = bytes(range(256)) * 400  # 102400 bytes
SHA = hashlib.sha256(PAYLOAD).hexdigest()


def load_module(name, path, stubs):
    saved = {k: sys.modules.get(k) for k in stubs}
    sys.modules.update(stubs)
    try:
        spec = importlib.util.spec_from_file_location(name, path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    finally:
        for key, value in saved.items():
            if value is None:
                sys.modules.pop(key, None)
            else:
                sys.modules[key] = value


def whisper_stub():
    stub = types.ModuleType("whisper")
    stub._MODELS = {"tiny": "https://example.invalid/models/%s/tiny.pt" % SHA}
    stub.available_models = lambda: ["tiny"]
    return stub


class RangeHandler(BaseHTTPRequestHandler):
    payload = PAYLOAD
    ignore_range = False
    seen_ranges = []
    hits = 0

    def log_message(self, *args):
        pass

    def do_GET(self):
        type(self).hits += 1
        range_header = self.headers.get("Range")
        type(self).seen_ranges.append(range_header)
        data = type(self).payload
        if range_header and not type(self).ignore_range:
            start = int(range_header.removeprefix("bytes=").rstrip("-"))
            if start >= len(data):
                self.send_response(416)
                self.send_header("Content-Range", "bytes */%d" % len(data))
                self.end_headers()
                return
            body = data[start:]
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, len(data) - 1, len(data)))
        else:
            body = data
            self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


@unittest.skipUnless(importlib.util.find_spec("requests"), "requests not installed")
class WhisperDownloadTest(unittest.TestCase):
    def setUp(self):
        RangeHandler.payload = PAYLOAD
        RangeHandler.ignore_range = False
        RangeHandler.seen_ranges = []
        RangeHandler.hits = 0
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), RangeHandler)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.url = "http://127.0.0.1:%d/models/%s/tiny.pt" % (self.server.server_address[1], SHA)
        self.root = tempfile.mkdtemp()
        self.wq = load_module("whisperquery", WHISPERQUERY, {"whisper": whisper_stub()})
        self.dest = Path(self.root) / "tiny.pt"
        self.part = Path(str(self.dest) + ".part")

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()

    def test_fresh_download_verified(self):
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(self.dest.read_bytes(), PAYLOAD)
        self.assertFalse(self.part.exists())

    def test_resume_sends_range(self):
        self.part.write_bytes(PAYLOAD[:40000])
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(RangeHandler.seen_ranges, ["bytes=40000-"])
        self.assertEqual(self.dest.read_bytes(), PAYLOAD)

    def test_server_ignoring_range_restarts(self):
        RangeHandler.ignore_range = True
        self.part.write_bytes(PAYLOAD[:40000])
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(self.dest.read_bytes(), PAYLOAD)  # not payload+prefix

    def test_416_complete_part_installs(self):
        self.part.write_bytes(PAYLOAD)
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(self.dest.read_bytes(), PAYLOAD)

    def test_hash_mismatch_quarantined_not_installed(self):
        RangeHandler.payload = b"x" * len(PAYLOAD)
        self.assertEqual(self.wq.download_model(self.url, self.root), 1)
        self.assertFalse(self.dest.exists())
        self.assertEqual(len(list(Path(self.root).glob("tiny.pt.bad-*"))), 1)

    def test_corrupt_existing_model_quarantined_and_redownloaded(self):
        self.dest.write_bytes(b"corrupt")
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(self.dest.read_bytes(), PAYLOAD)
        self.assertEqual(len(list(Path(self.root).glob("tiny.pt.bad-*"))), 1)

    def test_already_installed_no_network(self):
        self.dest.write_bytes(PAYLOAD)
        self.assertEqual(self.wq.download_model(self.url, self.root), 0)
        self.assertEqual(RangeHandler.hits, 0)

    def test_non_https_remote_refused(self):
        self.assertEqual(self.wq.download_model("http://example.com/models/%s/tiny.pt" % SHA, self.root), 1)
        self.assertFalse(self.dest.exists())


class WhisperTaskTest(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp()
        self.wq = load_module("whisperquery_tasks", WHISPERQUERY, {"whisper": whisper_stub()})

    def test_verify_ok_missing_corrupt(self):
        with self.assertRaises(SystemExit) as ctx:
            self.wq.main(task="verify", model="tiny", download_root=self.root)
        self.assertEqual(ctx.exception.code, 1)  # missing
        Path(self.root, "tiny.pt").write_bytes(PAYLOAD)
        self.assertEqual(self.wq.main(task="verify", model="tiny", download_root=self.root), 0)
        Path(self.root, "tiny.pt").write_bytes(b"corrupt")
        with self.assertRaises(SystemExit) as ctx:
            self.wq.main(task="verify", model="tiny", download_root=self.root)
        self.assertEqual(ctx.exception.code, 1)  # corrupt

    def test_size_unknown_model_exits_1_not_traceback(self):
        with self.assertRaises(SystemExit) as ctx:
            self.wq.main(task="size", model="nope")
        self.assertEqual(ctx.exception.code, 1)

    def test_whisper_root_honours_xdg(self):
        old = os.environ.get("XDG_CACHE_HOME")
        os.environ["XDG_CACHE_HOME"] = "/tmp/xdg-cache-test"
        try:
            self.assertEqual(self.wq.whisper_root(), "/tmp/xdg-cache-test/whisper")
        finally:
            if old is None:
                del os.environ["XDG_CACHE_HOME"]
            else:
                os.environ["XDG_CACHE_HOME"] = old


class SeamlessQueryTest(unittest.TestCase):
    def load(self, fail):
        stub = types.ModuleType("transformers")

        class Boom:
            @staticmethod
            def from_pretrained(name):
                if fail:
                    raise OSError("network down")
                return object()

        stub.AutoProcessor = Boom
        stub.SeamlessM4Tv2Model = Boom
        return load_module("seamlessquery", SEAMLESSQUERY, {"transformers": stub})

    def test_download_failure_exits_1(self):
        with self.assertRaises(SystemExit) as ctx:
            self.load(fail=True).main(task="download")
        self.assertEqual(ctx.exception.code, 1)

    def test_unknown_task_exits_1(self):
        with self.assertRaises(SystemExit) as ctx:
            self.load(fail=False).main(task="bogus")
        self.assertEqual(ctx.exception.code, 1)


class CheckPackagesTest(unittest.TestCase):
    def run_script(self, args, env_extra=None):
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        return subprocess.run([sys.executable, str(CHECKPACKAGES)] + args,
                              capture_output=True, text=True, timeout=120, env=env)

    def test_check_installed_and_missing(self):
        proc = self.run_script(["--check", "pip"])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("Missing", proc.stdout)
        proc = self.run_script(["--check", "definitely-not-installed-xyz123"])
        self.assertIn("definitely-not-installed-xyz123", proc.stdout)

    def test_install_failure_exits_1_with_failed_list(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = self.run_script(["--install", str(Path(tmp) / "nope.txt")],
                                   {"XDG_CACHE_HOME": tmp})
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAILED:", proc.stderr)
            # pip tmp folder honours XDG_CACHE_HOME (a10), not ~/.cache
            self.assertIn(str(Path(tmp) / "pip-kdenlive-tmp-folder"), proc.stdout)

    def test_upgrade_failure_exits_1(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = self.run_script(["--upgrade", str(Path(tmp) / "nope.txt")])
            self.assertEqual(proc.returncode, 1)
            self.assertIn("FAILED:", proc.stderr)


if __name__ == "__main__":
    unittest.main()
