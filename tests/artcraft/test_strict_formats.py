#!/usr/bin/env python3
"""Strict executable tests: formats registry, OTIO bridge manifest/relink,
shared templates (Phase 29). Stdlib unittest only; also passes under
``python3 -O`` (validation must not rely on ``assert``).

Run: python3 tests/artcraft/test_strict_formats.py [-v]
"""
import copy
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/artcraft"))
import formats  # noqa: E402
import otio_bridge as bridge  # noqa: E402
import templates  # noqa: E402


def good_manifest():
    return bridge.manifest("seq1", ["media/b.mp4", "media/a.wav"])


def good_template():
    return json.loads(
        (ROOT / "data/artcraft/templates/mcplive-template.json").read_text())


class FormatsTest(unittest.TestCase):
    def test_known_and_case_insensitive(self):
        self.assertTrue(any(a["id"] == "photocraft"
                            for a in formats.app_for("Hero.PSD")))
        self.assertTrue(formats.is_known_format("clip.mp4"))

    def test_unknown_format_is_empty_not_crash(self):
        self.assertEqual(formats.app_for("x.zzz"), [])
        self.assertEqual(formats.app_for("noextension"), [])
        self.assertEqual(formats.app_for(".psd"), [])  # hidden, no stem
        self.assertEqual(formats.app_for("x.psd.bak"), [])
        self.assertFalse(formats.is_known_format("x.zzz"))

    def test_bad_input_type_rejected(self):
        for bad in ("", "   ", None, 42, b"x.psd"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                formats.app_for(bad)

    def test_malformed_registry_rejected(self):
        good = formats.load()
        cases = []
        d = copy.deepcopy(good); d["schema"] = 2; cases.append(d)
        d = copy.deepcopy(good); d["schema"] = True; cases.append(d)
        d = copy.deepcopy(good); del d["apps"]; cases.append(d)
        d = copy.deepcopy(good); d["apps"] = []; cases.append(d)
        d = copy.deepcopy(good); d["apps"][0]["extensions"] = ["PSD"]
        cases.append(d)  # extensions must be canonical lowercase
        d = copy.deepcopy(good); d["apps"][0]["extensions"] = ["../psd"]
        cases.append(d)
        d = copy.deepcopy(good); d["apps"][1]["id"] = d["apps"][0]["id"]
        cases.append(d)  # duplicate app id
        d = copy.deepcopy(good); del d["apps"][0]["name"]; cases.append(d)
        d = copy.deepcopy(good); d["bridges"] = [{"id": "otio"}]
        cases.append(d)  # bridge missing fields
        for i, bad in enumerate(cases):
            with self.assertRaises(ValueError, msg=f"case {i}"):
                formats.validate_registry(bad)
        with self.assertRaises(ValueError):
            formats.validate_registry(["not", "a", "dict"])

    def test_load_malformed_file_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "formats.json"
            p.write_text("{not json")
            with self.assertRaises(ValueError):
                formats.load(p)
            p.write_text('{"schema": 1}')
            with self.assertRaises(ValueError):
                formats.load(p)

    def test_cli_unknown_and_usage(self):
        cli = [sys.executable, str(ROOT / "tools/artcraft/formats.py")]
        r = subprocess.run(cli + ["x.zzz"], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("unknown", (r.stdout + r.stderr).lower())
        r = subprocess.run(cli, capture_output=True, text=True)
        self.assertEqual(r.returncode, 2)
        self.assertNotIn("Traceback", r.stderr)
        r = subprocess.run(cli + ["x.psd"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0)
        self.assertIn("photocraft", r.stdout)


class OtioBridgeTest(unittest.TestCase):
    def test_roundtrip(self):
        m = good_manifest()
        self.assertTrue(bridge.validate(m))
        self.assertEqual(m["media"], ["media/a.wav", "media/b.mp4"])

    def test_manifest_rejects_traversal_and_absolute(self):
        for bad in ("../../etc/passwd", "../a.mp4", "media/../../a.mp4",
                    "/etc/passwd", "C:\\media\\a.mp4", "..\\a.mp4",
                    "media\\..\\..\\a.mp4", "", "  ", "a\x00.mp4",
                    "./a.mp4", "media//a.mp4"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                bridge.manifest("seq", [bad])

    def test_manifest_rejects_bad_fields(self):
        with self.assertRaises(ValueError):
            bridge.manifest("", ["a.mp4"])            # empty timeline
        with self.assertRaises(ValueError):
            bridge.manifest("seq", ["a.mp4"], direction="sideways")
        with self.assertRaises(ValueError):
            bridge.manifest("seq", ["a.mp4", "a.mp4"])  # duplicate media
        with self.assertRaises(ValueError):
            bridge.manifest("seq", "a.mp4")           # str, not list
        with self.assertRaises(ValueError):
            bridge.manifest("seq", [42])
        with self.assertRaises(ValueError):
            bridge.manifest("seq", [])                # no media

    def test_validate_malformed_manifest(self):
        good = good_manifest()
        cases = []
        for key in ("kind", "schema", "timeline", "direction", "media",
                    "lossy", "relink"):
            d = copy.deepcopy(good); del d[key]; cases.append(d)
        d = copy.deepcopy(good); d["schema"] = 99; cases.append(d)
        d = copy.deepcopy(good); d["schema"] = True; cases.append(d)
        d = copy.deepcopy(good); d["kind"] = "other"; cases.append(d)
        d = copy.deepcopy(good); d["media"] = "a.mp4"; cases.append(d)
        d = copy.deepcopy(good); d["media"] = ["../evil.mp4"]; cases.append(d)
        d = copy.deepcopy(good); d["media"] = ["/abs.mp4"]; cases.append(d)
        d = copy.deepcopy(good); d["media"] = ["a.mp4", "a.mp4"]
        cases.append(d)
        d = copy.deepcopy(good); d["direction"] = "sideways"; cases.append(d)
        d = copy.deepcopy(good); d["lossy"] = "effects"; cases.append(d)
        d = copy.deepcopy(good); d["relink"] = "anywhere"; cases.append(d)
        d = copy.deepcopy(good); d["timeline"] = ""; cases.append(d)
        for i, bad in enumerate(cases):
            with self.assertRaises(ValueError, msg=f"case {i}"):
                bridge.validate(bad)
        with self.assertRaises(ValueError):
            bridge.validate(["not-a-dict"])

    def test_relink_ok_missing_and_unsafe(self):
        with tempfile.TemporaryDirectory() as td:
            base = pathlib.Path(td) / "pkg"
            (base / "media").mkdir(parents=True)
            (base / "media/a.wav").write_bytes(b"x")
            outside = pathlib.Path(td) / "outside.mp4"
            outside.write_bytes(b"y")
            (base / "media/escape.mp4").symlink_to(outside)
            m = bridge.manifest(
                "seq", ["media/a.wav", "media/gone.mp4",
                        "media/escape.mp4"])
            report = bridge.check_relink(m, base)
            self.assertEqual(report["ok"], ["media/a.wav"])
            self.assertEqual(report["missing"], ["media/gone.mp4"])
            self.assertEqual(report["unsafe"], ["media/escape.mp4"])
            with self.assertRaises(ValueError):
                bridge.check_relink(m, pathlib.Path(td) / "no-such-dir")
            with self.assertRaises(ValueError):  # malformed manifest first
                bridge.check_relink({"kind": "x"}, base)


class TemplatesTest(unittest.TestCase):
    def test_starter_template_valid(self):
        self.assertTrue(templates.validate(good_template()))
        self.assertTrue(templates.validate(
            good_template(),
            required_slots=["title-art", "hero-still", "music"]))

    def test_missing_slot_rejected(self):
        t = good_template()
        del t["placeholders"][0]["slot"]
        with self.assertRaises(ValueError):
            templates.validate(t)
        with self.assertRaises(ValueError):  # required slot absent entirely
            templates.validate(good_template(),
                               required_slots=["title-art", "lower-third"])

    def test_malformed_template(self):
        good = good_template()
        cases = []
        for key in ("kind", "schema", "name", "profile", "tracks",
                    "placeholders"):
            d = copy.deepcopy(good); del d[key]; cases.append(d)
        d = copy.deepcopy(good); d["schema"] = True; cases.append(d)
        d = copy.deepcopy(good); d["profile"]["width"] = 0; cases.append(d)
        d = copy.deepcopy(good); d["profile"]["width"] = True; cases.append(d)
        d = copy.deepcopy(good); d["profile"]["height"] = -1080
        cases.append(d)
        d = copy.deepcopy(good); d["profile"]["fps"] = [25, 0]; cases.append(d)
        d = copy.deepcopy(good); d["profile"]["fps"] = 25; cases.append(d)
        d = copy.deepcopy(good); d["tracks"] = []; cases.append(d)
        d = copy.deepcopy(good); d["tracks"][0]["kind"] = "hologram"
        cases.append(d)
        d = copy.deepcopy(good); d["tracks"][1]["name"] = d["tracks"][0]["name"]
        cases.append(d)  # duplicate track name
        d = copy.deepcopy(good)
        d["placeholders"][1]["slot"] = d["placeholders"][0]["slot"]
        cases.append(d)  # duplicate slot
        d = copy.deepcopy(good); d["placeholders"][0]["slot"] = "../evil"
        cases.append(d)  # slot path traversal
        d = copy.deepcopy(good); d["placeholders"][0]["app"] = "nopecraft"
        cases.append(d)  # unknown suite app
        d = copy.deepcopy(good); d["placeholders"][0]["format"] = "wav"
        cases.append(d)  # format not owned by that app (vectorcraft)
        d = copy.deepcopy(good); d["placeholders"][0]["format"] = ".svg"
        cases.append(d)
        d = copy.deepcopy(good); d["placeholders"] = {}; cases.append(d)
        for i, bad in enumerate(cases):
            with self.assertRaises(ValueError, msg=f"case {i}"):
                templates.validate(bad)
        with self.assertRaises(ValueError):
            templates.validate("not-a-dict")

    def test_cli(self):
        cli = [sys.executable, str(ROOT / "tools/artcraft/templates.py")]
        r = subprocess.run(
            cli + [str(ROOT / "data/artcraft/templates/mcplive-template.json")],
            capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        with tempfile.TemporaryDirectory() as td:
            p = pathlib.Path(td) / "t.json"
            p.write_text('{"kind": "shared-template", "schema": 1}')
            r = subprocess.run(cli + [str(p)], capture_output=True, text=True)
            self.assertNotEqual(r.returncode, 0)
            self.assertNotIn("Traceback", r.stderr)
        r = subprocess.run(cli, capture_output=True, text=True)
        self.assertEqual(r.returncode, 2)
        self.assertNotIn("Traceback", r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
