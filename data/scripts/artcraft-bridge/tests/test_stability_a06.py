"""A06 stability: assets index + cross-app orchestrator edge cases.

Behavioral tests through the public API/CLI only (no source grepping):
invalid workflows, missing/circular/forward references, a step failing
mid-workflow, dry-run side-effect freedom, index duplicates/broken
symlinks, and the bin manifest.
"""
import contextlib
import hashlib
import io
import json
import os
import pathlib
import sys
import tempfile
import textwrap
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).parent.parent))
from mcplive_artcraft.assets import bin_manifest, classify, index_assets, write_manifest
from mcplive_artcraft.cli import main as cli_main
from mcplive_artcraft.mcp import McpError
from mcplive_artcraft.orchestrator import Orchestrator

# Fake MCP server: appends every tool call name to argv[1], writes a spawn
# marker to argv[2] on startup, tool "boom" fails with isError.
FAKE = textwrap.dedent("""
    import json, sys
    calls_path, marker_path = sys.argv[1], sys.argv[2]
    open(marker_path, "w").write("spawned")
    for line in sys.stdin:
        m = json.loads(line)
        if "id" not in m:
            continue
        if m["method"] == "initialize":
            r = {"serverInfo": {"name": "fake"}}
        elif m["method"] == "tools/call":
            name = m["params"]["name"]
            with open(calls_path, "a") as f:
                f.write(name + "\\n")
            if name == "boom":
                r = {"isError": True, "content": "kaboom"}
            else:
                r = {"echoed": m["params"]["arguments"]}
        else:
            r = {}
        print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": r}), flush=True)
""")


def step(sid, tool="echo", arguments=None, server="mcplive"):
    s = {"id": sid, "server": server, "tool": tool}
    if arguments is not None:
        s["arguments"] = arguments
    return s


class InvalidWorkflow(unittest.TestCase):
    def setUp(self):
        self.orch = Orchestrator({"mcplive": ["/nonexistent-bin"]})

    def assert_invalid(self, wf):
        with self.assertRaises(McpError, msg=repr(wf)):
            self.orch.run(wf, dry_run=True)

    def test_shape_errors_are_mcperror(self):
        for wf in (
            None, [], "x", {}, {"steps": []}, {"steps": "abc"},
            {"steps": ["x"]}, {"steps": [None]},
            {"steps": [{"server": "mcplive", "tool": "t"}]},
            {"steps": [step("")]}, {"steps": [step("a.b")]},
            {"steps": [step(1)]}, {"steps": [step("a", tool="")]},
            {"steps": [step("a", tool=None)]},
            {"steps": [step("a", server="")]},
            {"steps": [step("a", arguments=[1])]},
            {"steps": [step("a", arguments="x")]},
            {"vars": [], "steps": [step("a")]},
            {"vars": {1: "x"}, "steps": [step("a")]},
            {"vars": {"a.b": "x"}, "steps": [step("a")]},
            {"steps": [step("a"), step("a")]},  # duplicate id
            {"steps": [step("a", server="nope")]},
        ):
            self.assert_invalid(wf)

    def test_reference_errors_rejected_before_any_spawn(self):
        for wf in (
            # missing var / missing step
            {"steps": [step("a", arguments={"x": "${var.nope}"})]},
            {"steps": [step("a", arguments={"x": "pre ${var.nope} post"})]},
            {"steps": [step("a", arguments={"x": "${step.nope.y}"})]},
            # forward and self reference (circular by construction)
            {"steps": [step("a", arguments={"x": "${step.b.y}"}), step("b")]},
            {"steps": [step("a", arguments={"x": "${step.a.y}"})]},
            # malformed / unknown namespace references must not pass through
            {"steps": [step("a", arguments={"x": "${foo.bar}"})]},
            {"steps": [step("a", arguments={"x": "${var}"})]},
            {"steps": [step("a", arguments={"x": "${var.}"})]},
            {"steps": [step("a", arguments={"x": "${var.x"})]},
            {"steps": [step("a", arguments={"${var.nope}": 1})]},
            # vars: missing, circular (direct + indirect), step ref in var
            {"vars": {"a": "${var.nope}"}, "steps": [step("s")]},
            {"vars": {"a": "${var.a}"}, "steps": [step("s")]},
            {"vars": {"a": "${var.b}", "b": "${var.a}"}, "steps": [step("s")]},
            {"vars": {"a": "${step.s.y}"}, "steps": [step("s")]},
        ):
            self.assert_invalid(wf)


class DryRun(unittest.TestCase):
    def test_dry_run_spawns_nothing_and_plan_is_a_copy(self):
        with tempfile.TemporaryDirectory() as t:
            marker = pathlib.Path(t) / "spawned"
            script = pathlib.Path(t) / "fake.py"
            script.write_text(FAKE)
            cmd = [sys.executable, str(script), str(pathlib.Path(t) / "calls"), str(marker)]
            orch = Orchestrator({"mcplive": cmd})
            wf = {"vars": {"x": "hi"}, "steps": [step("a", arguments={"v": "${var.x}"})]}
            out = orch.run(wf, dry_run=True)
            self.assertTrue(out["dry_run"])
            self.assertFalse(marker.exists(), "dry-run spawned a server")
            out["plan"][0]["arguments"]["v"] = "mutated"
            self.assertEqual(wf["steps"][0]["arguments"]["v"], "${var.x}")

    def test_dry_run_valid_with_uninstalled_binary(self):
        orch = Orchestrator({"mcplive": ["/definitely/not/here"]})
        out = orch.run({"steps": [step("a")]}, dry_run=True)
        self.assertEqual([p["id"] for p in out["plan"]], ["a"])


class Execution(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = pathlib.Path(self.tmp.name)
        self.calls = t / "calls"
        script = t / "fake.py"
        script.write_text(FAKE)
        self.cmd = [sys.executable, str(script), str(self.calls), str(t / "marker")]
        self.orch = Orchestrator({"mcplive": self.cmd, "lightcraft": self.cmd})

    def tearDown(self):
        self.tmp.cleanup()

    def called(self):
        return self.calls.read_text().splitlines() if self.calls.exists() else []

    def test_mid_workflow_failure_reports_partial_and_stops(self):
        wf = {"steps": [step("a"), step("b", tool="boom"), step("c")]}
        with self.assertRaises(McpError) as cm:
            self.orch.run(wf)
        self.assertIn("b", str(cm.exception))
        self.assertEqual(cm.exception.failed_step, "b")
        self.assertEqual(list(cm.exception.partial_results), ["a"])
        self.assertEqual(self.called(), ["echo", "boom"])  # c never ran

    def test_missing_runtime_field_is_mcperror_with_partial(self):
        for ref in ("${step.a.echoed.nope}", "x=${step.a.echoed.nope}",
                    "${step.a.echoed.9}"):
            wf = {"steps": [step("a", arguments={"v": 1}),
                            step("b", arguments={"x": ref})]}
            with self.assertRaises(McpError, msg=ref) as cm:
                self.orch.run(wf)
            self.assertEqual(cm.exception.failed_step, "b")
            self.assertIn("a", cm.exception.partial_results)

    def test_var_chain_and_native_types(self):
        wf = {"vars": {"a": "${var.b}", "b": "hi", "lst": [1, 2]},
              "steps": [step("s", arguments={"v": "${var.a}", "l": "${var.lst}",
                                             "n": 3, "flag": True})]}
        out = self.orch.run(wf)
        self.assertEqual(out["results"]["s"]["echoed"],
                         {"v": "hi", "l": [1, 2], "n": 3, "flag": True})


class AssetIndex(unittest.TestCase):
    def test_duplicates_broken_symlink_and_loop(self):
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            (p / "a.jpg").write_bytes(b"x")
            (p / "sub").mkdir()
            (p / "sub" / "b.png").write_bytes(b"y")
            os.symlink(p / "a.jpg", p / "link.jpg")          # dup of a.jpg
            os.symlink(p / "gone.jpg", p / "broken.jpg")     # broken: skip
            os.symlink(p / "sub", p / "sub-link")            # dup dir tree
            os.symlink(p, p / "loop")                        # cycle: terminate
            assets = index_assets({"lightcraft_library": [p, p, pathlib.Path(t + "/./")]})
            names = sorted(pathlib.Path(a.path).name for a in assets)
            self.assertEqual(names, ["a.jpg", "b.png"])
            self.assertTrue(all(a.kind == "photo" for a in assets))

    def test_classify_is_deterministic(self):
        # .png/.jpg belong to both photo and material; materials root must
        # win deterministically regardless of set/hash ordering.
        for _ in range(20):
            self.assertEqual(classify(pathlib.Path("x.png"), {"material", "photo"}),
                             "material")
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            (p / "tex.png").write_bytes(b"x")
            assets = index_assets({"materials": [p]})
            self.assertEqual([a.kind for a in assets], ["material"])

    def test_single_root_and_hash_and_limit(self):
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            data = b"z" * 200_000
            (p / "a.jpg").write_bytes(data)
            (p / "b.jpg").write_bytes(b"y")
            assets = index_assets({"lightcraft_library": p}, hash_files=True)
            by_name = {pathlib.Path(a.path).name: a for a in assets}
            self.assertEqual(by_name["a.jpg"].sha256, hashlib.sha256(data).hexdigest())
            self.assertEqual(len(index_assets({"lightcraft_library": [p]}, limit=1)), 1)
            self.assertEqual(index_assets({"lightcraft_library": [p]}, limit=0), [])
            with self.assertRaises(ValueError):
                index_assets({"lightcraft_library": [p]}, limit=-1)


class Manifest(unittest.TestCase):
    def test_dedupes_and_sorts(self):
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            for name in ("b.jpg", "a.jpg"):
                (p / name).write_bytes(b"x")
            (p / "warm.cube").write_text("t")
            assets = index_assets({"lightcraft_library": [p], "luts": [p]})
            m = bin_manifest(assets + assets)  # duplicated input
            self.assertEqual([pathlib.Path(i["path"]).name for i in m["items"]],
                             ["a.jpg", "b.jpg"])
            self.assertEqual(len(m["luts"]), 1)

    def test_write_manifest_folder_parents_and_atomic(self):
        with tempfile.TemporaryDirectory() as t:
            p = pathlib.Path(t)
            (p / "a.jpg").write_bytes(b"x")
            assets = index_assets({"lightcraft_library": [p]})
            dest = p / "deep" / "nested" / "bin.json"
            write_manifest(assets, dest, folder="Craft")
            m = json.loads(dest.read_text())
            self.assertEqual(m["folder"], "Craft")
            self.assertEqual(m["items"][0]["folder"], "Craft/lightcraft_library")
            leftovers = [x.name for x in dest.parent.iterdir() if x.name != "bin.json"]
            self.assertEqual(leftovers, [])
            for bad in ("", "/", "../escape", "a//b", "a/./b"):
                with self.assertRaises(ValueError, msg=bad):
                    bin_manifest(assets, folder=bad)


class Cli(unittest.TestCase):
    def run_cli(self, argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli_main(argv)
        return code, out.getvalue(), err.getvalue()

    def test_run_unknown_server_real_run_is_unavailable_not_spawn(self):
        with tempfile.TemporaryDirectory() as t:
            wf = pathlib.Path(t) / "wf.json"
            wf.write_text(json.dumps({"steps": [
                {"id": "a", "server": "nope-craft", "tool": "t"}]}))
            code, _, err = self.run_cli(["run", str(wf)])
            self.assertEqual(code, 3)
            self.assertIn("unavailable", err)
            code, out, _ = self.run_cli(["run", str(wf), "--dry-run"])
            self.assertEqual(code, 0)
            self.assertTrue(json.loads(out)["dry_run"])

    def test_run_bad_inputs_exit_3_without_traceback(self):
        with tempfile.TemporaryDirectory() as t:
            bad = pathlib.Path(t) / "bad.json"
            bad.write_text("{not json")
            self.assertEqual(self.run_cli(["run", str(bad)])[0], 3)
            self.assertEqual(self.run_cli(["run", str(pathlib.Path(t) / "missing.json")])[0], 3)
            lst = pathlib.Path(t) / "list.json"
            lst.write_text("[1, 2]")
            self.assertEqual(self.run_cli(["run", str(lst), "--dry-run"])[0], 3)
            self.assertEqual(
                self.run_cli(["run", "lut-grade-export", "--dry-run",
                              "--var", "noequals"])[0], 3)

    def test_recipe_dry_run_needs_its_vars(self):
        code, _, err = self.run_cli(["run", "lut-grade-export", "--dry-run"])
        self.assertEqual(code, 3)  # ${var.lut} / ${var.output} missing
        self.assertIn("var.clip_id", err)  # A14 recipe schema
        code, out, _ = self.run_cli(["run", "lut-grade-export", "--dry-run",
                                     "--var", "clip_id=c1", "--var", "catalog_id=lut", "--var", "effect_params={}",
                                     "--var", "output=out.mp4"])
        self.assertEqual(code, 0)
        self.assertTrue(json.loads(out)["dry_run"])


if __name__ == "__main__":
    unittest.main()
