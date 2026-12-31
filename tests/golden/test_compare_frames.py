#!/usr/bin/env python3
"""Unit tests for compare_frames (stdlib unittest, no fixtures on disk
except temp files). Run: python3 -m unittest test_compare_frames -v"""
import gzip
import json
import tempfile
import unittest
import wave
from pathlib import Path

import compare_frames as cf


class Metrics(unittest.TestCase):
    def test_identical(self):
        m = cf.compare_bytes(b"\x00\x80\xff" * 100, b"\x00\x80\xff" * 100)
        self.assertTrue(m["identical"])
        self.assertEqual(m["diff_bytes"], 0)
        self.assertEqual(m["pct_diff_bytes"], 0.0)
        self.assertEqual(m["maxdiff"], 0)
        self.assertIsNone(m["psnr_db"])  # infinite

    def test_one_byte(self):
        a = bytearray(1000)
        b = bytearray(1000)
        b[500] = 1
        m = cf.compare_bytes(bytes(a), bytes(b))
        self.assertFalse(m["identical"])
        self.assertEqual(m["diff_bytes"], 1)
        self.assertAlmostEqual(m["pct_diff_bytes"], 0.1)
        self.assertEqual(m["maxdiff"], 1)
        self.assertAlmostEqual(m["mae"], 0.001)
        self.assertGreater(m["psnr_db"], 70)

    def test_maxdiff_and_psnr_known(self):
        m = cf.compare_bytes(bytes([0] * 4), bytes([255] * 4))
        self.assertEqual(m["maxdiff"], 255)
        self.assertEqual(m["psnr_db"], 0.0)
        self.assertEqual(m["pct_diff_bytes"], 100.0)

    def test_s16le_units(self):
        import struct
        a = struct.pack("<4h", 0, 1000, -1000, 32767)
        b = struct.pack("<4h", 0, 1001, -1000, 32767)
        m = cf.compare_bytes(a, b, "s16le")
        self.assertEqual(m["maxdiff"], 1)          # 1 LSB, not byte units
        self.assertEqual(m["pct_diff_samples"], 25.0)
        self.assertGreater(m["psnr_db"], 90)

    def test_per_frame(self):
        a = b"\x01" * 8 + b"\x02" * 8
        b = b"\x01" * 8 + b"\x03" * 8
        m = cf.compare_bytes(a, b, frame_size=8)
        self.assertEqual(m["frames_total"], 2)
        self.assertEqual(m["frames_identical"], 1)
        self.assertTrue(m["frames"][0]["identical"])
        self.assertFalse(m["frames"][1]["identical"])


class Verdicts(unittest.TestCase):
    def test_exact_fails_on_one_byte(self):
        m = cf.compare_bytes(b"a" * 100, b"a" * 99 + b"b")
        passed, reasons = cf.verdict(m, "exact", {})
        self.assertFalse(passed)
        self.assertTrue(reasons)

    def test_tolerance(self):
        m = cf.compare_bytes(bytes(1000), bytes([1]) + bytes(999))
        ok, _ = cf.verdict(m, "tolerance", {"max_pct_diff_bytes": 1.0,
                                            "max_mae": 0.01, "max_diff": 2,
                                            "min_psnr_db": 40})
        self.assertTrue(ok)
        bad, reasons = cf.verdict(m, "tolerance",
                                  {"max_pct_diff_bytes": 0.01})
        self.assertFalse(bad)
        self.assertTrue(any("pct_diff" in r for r in reasons))

    def test_size_mismatch_is_structural_fail(self):
        m = cf.compare_bytes(b"a" * 10, b"a" * 11)
        for mode in ("tolerance", "statistical"):
            passed, _ = cf.verdict(m, mode, {"max_pct_diff_bytes": 100,
                                             "max_mae": 255, "max_diff": 255})
            self.assertFalse(passed, mode)
        passed, reasons = cf.verdict(m, "structural", {})
        self.assertTrue(passed)
        self.assertTrue(any("size differs" in r for r in reasons))

    def test_statistical_permutation_passes_exact_fails(self):
        a = bytes(range(256)) * 4
        b = a[::-1]  # same mean/rms/peak, every byte moved
        m = cf.compare_bytes(a, b)
        self.assertFalse(cf.verdict(m, "exact", {})[0])
        self.assertTrue(cf.verdict(m, "statistical",
                                   {"max_mean_rel_diff": 0.01,
                                    "max_rms_rel_diff": 0.01})[0])

    def test_skip_is_loud_pass(self):
        m = cf.compare_bytes(b"\x00" * 10, b"\xff" * 10)
        passed, reasons = cf.verdict(m, "skip", {})
        self.assertTrue(passed)
        self.assertIn("SKIPPED", reasons[0])


class Registry(unittest.TestCase):
    def test_brief_services_present(self):
        for svc in ("cairoaffineblend", "elbg", "graphmonitor", "random",
                    "sox", "mbeq", "1197", "chebstortion", "1430",
                    "fractal_doubler", "2156"):
            name, entry = cf.registry_entry(svc)
            self.assertIsNotNone(entry, svc)
            self.assertIn("evidence", entry, svc)

    def test_quarantine_modes(self):
        self.assertEqual(cf.registry_entry("ladspa.1197")[1]["mode"], "skip")
        self.assertEqual(cf.registry_entry("ladspa.1430")[1]["mode"], "skip")
        self.assertEqual(cf.registry_entry("graphmonitor")[1]["mode"],
                         "structural")
        self.assertEqual(cf.registry_entry("unknown.service"), (None, None))


class Files(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.p = Path(self.dir.name)

    def tearDown(self):
        self.dir.cleanup()

    def test_gzip_golden(self):
        raw = bytes(range(256)) * 40
        (self.p / "a.rgba.gz").write_bytes(gzip.compress(raw, mtime=0))
        (self.p / "b.rgba").write_bytes(raw)
        r = cf.compare_files(self.p / "a.rgba.gz", self.p / "b.rgba")
        self.assertTrue(r["passed"])
        self.assertTrue(r["metrics"]["identical"])

    def test_wav_pcm_extracted(self):
        for name, val in (("a.wav", 1000), ("b.wav", 1000)):
            with wave.open(str(self.p / name), "wb") as w:
                w.setnchannels(1); w.setsampwidth(2); w.setframerate(48000)
                import struct
                w.writeframes(struct.pack("<100h", *([val] * 100)))
        r = cf.compare_files(self.p / "a.wav", self.p / "b.wav")
        self.assertTrue(r["metrics"]["identical"])
        self.assertEqual(r["metrics"]["sample_format"], "s16le")

    def test_service_mode_applied_and_cli_exit_codes(self):
        (self.p / "a.bin").write_bytes(bytes(range(256)) * 4)
        (self.p / "b.bin").write_bytes((bytes(range(256)) * 4)[::-1])
        # random = statistical: permutation passes; exact would fail
        self.assertEqual(cf.main([str(self.p / "a.bin"),
                                  str(self.p / "b.bin"),
                                  "--service", "avfilter.random"]), 0)
        self.assertEqual(cf.main([str(self.p / "a.bin"),
                                  str(self.p / "b.bin")]), 1)
        self.assertEqual(cf.main([str(self.p / "nope"),
                                  str(self.p / "b.bin")]), 2)

    def test_manifest(self):
        (self.p / "a.bin").write_bytes(b"x" * 100)
        (self.p / "b.bin").write_bytes(b"x" * 100)
        manifest = self.p / "m.json"
        manifest.write_text(json.dumps(
            [{"a": str(self.p / "a.bin"), "b": str(self.p / "b.bin")},
             {"a": str(self.p / "a.bin"), "b": str(self.p / "b.bin"),
              "service": "ladspa.1197"}]))
        out = self.p / "report.json"
        self.assertEqual(cf.main(["--manifest", str(manifest),
                                  "--json", str(out)]), 0)
        report = json.loads(out.read_text())
        self.assertEqual(report["total"], 2)
        self.assertEqual(report["skipped"], 1)


if __name__ == "__main__":
    unittest.main()
