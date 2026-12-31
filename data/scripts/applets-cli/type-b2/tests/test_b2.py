#!/usr/bin/env python3
"""Testes dos geradores B2. Gera mídia sintética com ffmpeg (se houver).

Rodar: python3 -m unittest discover -s tests -v   (a partir de type-b2/)
"""
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import mcplive_b2 as b2  # noqa: E402

HAVE_FFMPEG = shutil.which("ffmpeg") and shutil.which("ffprobe")


def make_video(path: Path, seconds: float, burst_at: float | None,
               size: str = "320x180", color: str = "red") -> None:
    """Vídeo colorido; se burst_at, rajada de ruído de 0.3s nesse instante."""
    if burst_at is None:
        audio = ["-f", "lavfi", "-i", "anullsrc=r=44100:cl=stereo"]
        filt = None
    else:
        audio = ["-f", "lavfi", "-i",
                 f"anoisesrc=d={seconds}:r=44100:a=0.9,afade=t=in:st=0:d=0.01"]
        filt = (f"[1:a]atrim=0:0.3,adelay={int(burst_at*1000)}|{int(burst_at*1000)},"
                f"apad=whole_dur={seconds}[a]")
    cmd = ["ffmpeg", "-v", "error", "-y",
           "-f", "lavfi", "-i", f"color=c={color}:s={size}:r=25:d={seconds}",
           *audio]
    if filt:
        cmd += ["-filter_complex", filt, "-map", "0:v", "-map", "[a]"]
    cmd += ["-t", str(seconds), "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-c:a", "aac", str(path)]
    subprocess.run(cmd, check=True, capture_output=True)


@unittest.skipUnless(HAVE_FFMPEG, "ffmpeg/ffprobe ausentes")
class B2Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="b2test-"))
        # cam A: evento aos 2s; cam B começou 2s antes -> evento aos 4s nela
        make_video(cls.tmp / "camA.mp4", 8, burst_at=2.0, color="red")
        make_video(cls.tmp / "camB.mp4", 10, burst_at=4.0, color="blue")
        make_video(cls.tmp / "main.mp4", 6, burst_at=None, color="green")
        make_video(cls.tmp / "intro.mp4", 2, burst_at=None, color="yellow")
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                        "color=c=purple:s=320x180", "-frames:v", "1",
                        str(cls.tmp / "outro.png")], check=True)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_cli(self, *argv):
        out = subprocess.run([sys.executable,
                              str(Path(b2.__file__)), *argv],
                             capture_output=True, text=True)
        return out

    def test_audio_lag(self):
        lag, conf = b2.audio_lag_seconds(self.tmp / "camA.mp4",
                                         self.tmp / "camB.mp4")
        self.assertAlmostEqual(lag, 2.0, delta=0.05)
        self.assertGreater(conf, 0.3)

    def test_multicam_sync_e_cortes(self):
        proj = self.tmp / "multi.kdenlive"
        out = self.run_cli("multicam", "--angle", str(self.tmp / "camA.mp4"),
                           "--angle", str(self.tmp / "camB.mp4"),
                           "--sync", "audio", "--cuts", "0:1,3:2,5:1",
                           "-o", str(proj), "--json")
        self.assertEqual(out.returncode, 0, out.stderr + out.stdout)
        data = json.loads(out.stdout)
        self.assertTrue(data["ok"])
        self.assertAlmostEqual(data["sync"][1]["shift_seconds"], -2.0, delta=0.05)
        self.assertEqual(data["video_tracks"], 3)  # 2 ângulos + programa
        self.assertEqual(len(data["cuts"]), 3)
        self.assertTrue(b2.validate_project(proj, strict_files=True)["ok"])

    def test_multicam_offset_manual(self):
        proj = self.tmp / "multi-manual.kdenlive"
        out = self.run_cli("multicam", "--angle", str(self.tmp / "camA.mp4"),
                           "--angle", str(self.tmp / "camB.mp4"),
                           "--offsets", "0,1.5", "-o", str(proj), "--json")
        self.assertEqual(out.returncode, 0, out.stdout)
        root = ET.parse(proj).getroot()
        blanks = [b.get("length") for b in root.iter("blank")]
        self.assertIn("00:00:01.500", blanks)

    def test_intro_outro(self):
        proj = self.tmp / "final.kdenlive"
        out = self.run_cli("intro-outro", "--intro", str(self.tmp / "intro.mp4"),
                           "--video", str(self.tmp / "main.mp4"),
                           "--outro", str(self.tmp / "outro.png"),
                           "--outro-duration", "2", "--fade", "0.5",
                           "--title", "Olá", "-o", str(proj), "--json")
        self.assertEqual(out.returncode, 0, out.stdout)
        data = json.loads(out.stdout)
        self.assertEqual([p["part"] for p in data["parts"]],
                         ["intro", "main", "outro"])
        self.assertAlmostEqual(data["duration_seconds"], 10.0, delta=0.1)
        self.assertTrue(b2.validate_project(proj, strict_files=True)["ok"])

    def test_shorts(self):
        out_dir = self.tmp / "shorts"
        out = self.run_cli("shorts", "--input", str(self.tmp / "main.mp4"),
                           "--segments", "0-2,3-5", "--out-dir", str(out_dir),
                           "--json")
        self.assertEqual(out.returncode, 0, out.stdout)
        data = json.loads(out.stdout)
        self.assertEqual(data["count"], 2)
        self.assertTrue((out_dir / "manifest.json").is_file())
        for short in data["shorts"]:
            proj = Path(short["project"])
            root = ET.parse(proj).getroot()
            profile = root.find("profile")
            self.assertEqual((profile.get("width"), profile.get("height")),
                             ("1080", "1920"))
            self.assertTrue(b2.validate_project(proj, strict_files=True)["ok"])

    def test_validate_e_erros_json(self):
        out = self.run_cli("multicam", "--angle", str(self.tmp / "camA.mp4"),
                           "-o", str(self.tmp / "x.kdenlive"), "--json")
        self.assertEqual(out.returncode, 2)
        self.assertFalse(json.loads(out.stdout)["ok"])
        bad = self.tmp / "bad.kdenlive"
        bad.write_text("<mlt><profile/></mlt>")
        result = b2.validate_project(bad)
        self.assertFalse(result["ok"])


if __name__ == "__main__":
    unittest.main()
