"""a01 stability (chroma): --sample malformado sem traceback, --at NaN,
saida=entrada recusada, NaN nos parametros."""
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).parent
spec = importlib.util.spec_from_file_location("chroma", HERE / "script.py")
chroma = importlib.util.module_from_spec(spec)
sys.modules["chroma"] = chroma
spec.loader.exec_module(chroma)
SRC = HERE.parents[3] / "artifacts" / "verde-sintetico.mp4"


class ChromaStability(unittest.TestCase):
    def run_cli(self, *args):
        return subprocess.run([sys.executable, str(HERE / "script.py"), *args],
                              capture_output=True, text=True, timeout=120)

    def test_sample_malformed_no_traceback(self):
        if not SRC.is_file():
            self.skipTest("artefato ausente")
        for sample in ("abc", "1", "1,2,3", "1.5,2"):
            r = self.run_cli("--input", str(SRC), "--sample", sample)
            self.assertEqual(r.returncode, 2, sample)
            self.assertNotIn("Traceback", r.stderr)

    def test_at_nan_rejected(self):
        if not SRC.is_file():
            self.skipTest("artefato ausente")
        r = self.run_cli("--input", str(SRC), "--at", "nan",
                         "--sample-corner", "--mcp-plan", "clip:x")
        self.assertEqual(r.returncode, 2)
        self.assertNotIn("Traceback", r.stderr)

    def test_nan_params_rejected(self):
        with self.assertRaises(chroma.ChromaError):
            chroma.ChromaParams(tolerance=float("nan")).validate()
        with self.assertRaises(chroma.ChromaError):
            chroma.mcp_plan(chroma.ChromaParams(spill=float("inf")))

    def test_export_over_input_refused(self):
        if not SRC.is_file():
            self.skipTest("artefato ausente")
        before = SRC.read_bytes()
        with self.assertRaises(chroma.ChromaError):
            chroma.export(SRC, chroma.ChromaParams(color="00B140"), "webm", SRC)
        self.assertEqual(SRC.read_bytes(), before)

    def test_export_over_symlink_to_input_refused(self):
        if not SRC.is_file():
            self.skipTest("artefato ausente")
        with tempfile.TemporaryDirectory() as td:
            link = Path(td) / "link.webm"
            os.symlink(SRC, link)
            with self.assertRaises(chroma.ChromaError):
                chroma.export(SRC, chroma.ChromaParams(color="00B140"), "webm", link)


if __name__ == "__main__":
    unittest.main()
