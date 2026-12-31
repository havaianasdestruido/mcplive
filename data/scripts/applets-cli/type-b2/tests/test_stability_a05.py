"""Regressões de estabilidade a05 (sync, limites, validador, CLI)."""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(HERE))
import mcplive_b2 as b2  # noqa: E402

MEDIA = HERE / "examples" / "media"


def cli(*args):
    p = subprocess.run([sys.executable, str(HERE / "mcplive_b2.py"), *args],
                       capture_output=True, text=True, timeout=120)
    return p.returncode, json.loads(p.stdout)


class TestSyncLimits(unittest.TestCase):
    def test_silence_does_not_invent_lag(self):
        with tempfile.TemporaryDirectory() as d:
            files = []
            for name, color in (("a.mp4", "black"), ("b.mp4", "white")):
                f = Path(d) / name
                subprocess.run(
                    ["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                     f"color={color}:s=160x90:r=25:d=4", "-f", "lavfi", "-i",
                     "anullsrc=r=48000:cl=stereo", "-t", "4", "-shortest",
                     str(f)], check=True, capture_output=True)
                files.append(f)
            self.assertEqual(b2.audio_lag_seconds(files[0], files[1]),
                             (0.0, 0.0))

    def test_known_lag_and_bad_max_lag(self):
        lag, conf = b2.audio_lag_seconds(MEDIA / "camA.mp4",
                                         MEDIA / "camB.mp4")
        self.assertAlmostEqual(lag, 2.0, places=2)
        self.assertGreater(conf, 0.9)
        with self.assertRaises(b2.B2Error):
            b2.audio_lag_seconds(MEDIA / "camA.mp4", MEDIA / "camB.mp4",
                                 max_lag=-1)


class TestCliGuards(unittest.TestCase):
    def test_validate_missing_is_json_error(self):
        code, payload = cli("validate", "nao-existe.kdenlive", "--json")
        self.assertEqual(code, 2)
        self.assertFalse(payload["ok"])

    def test_multicam_nan_and_no_overlap(self):
        with tempfile.TemporaryDirectory() as d:
            out = str(Path(d) / "m.kdenlive")
            for offsets in ("0,nan", "0,100000"):
                code, payload = cli(
                    "multicam", "--angle", str(MEDIA / "camA.mp4"),
                    "--angle", str(MEDIA / "camB.mp4"),
                    "--offsets", offsets, "-o", out, "--json")
                self.assertEqual(code, 2, offsets)
                self.assertFalse(payload["ok"])

    def test_intro_outro_trim_beyond_and_negative_image(self):
        with tempfile.TemporaryDirectory() as d:
            out = str(Path(d) / "io.kdenlive")
            code, _ = cli("intro-outro", "--intro", str(MEDIA / "intro.mp4"),
                          "--video", str(MEDIA / "main.mp4"),
                          "--trim-start", "100", "--trim-end", "200",
                          "-o", out, "--json")
            self.assertEqual(code, 2)
            code, _ = cli("intro-outro", "--video", str(MEDIA / "main.mp4"),
                          "--outro", str(MEDIA / "outro.png"),
                          "--outro-duration=-3", "-o", out, "--json")
            self.assertEqual(code, 2)

    def test_shorts_every_zero_and_prefix_traversal(self):
        with tempfile.TemporaryDirectory() as d:
            code, _ = cli("shorts", "--input", str(MEDIA / "main.mp4"),
                          "--every", "0", "--out-dir", d, "--json")
            self.assertEqual(code, 2)
            code, _ = cli("shorts", "--input", str(MEDIA / "main.mp4"),
                          "--segments", "0-2", "--prefix", "../evil",
                          "--out-dir", d, "--json")
            self.assertEqual(code, 2)
            self.assertFalse((Path(d).parent / "evil-01.kdenlive").exists())


if __name__ == "__main__":
    unittest.main()
