#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 MCPLive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Testes do organize_bin (somente stdlib): python3 -m unittest -v"""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import organize_bin as ob  # noqa: E402

CLIPS = [
    {"id": "a", "name": "praia", "path": "/midia/praia.mp4", "type": "video",
     "duration_seconds": 95, "recorded_at": "2026-12-20T10:00:00",
     "bin_folder": ""},
    {"id": "b", "name": "praia", "path": "/midia/outra/praia.mp4",
     "duration": "0:00:05", "created_at": "2026-12-21"},
    {"id": "c", "name": "trilha", "path": "/midia/trilha.wav",
     "duration": "3m30s", "modified_at": "2026-11-02T08:00:00"},
    {"id": "d", "name": "logo", "path": "/midia/logo.png"},
]


def make_plan(clips=CLIPS, **overrides):
    params = ob.merge_params({}, overrides)
    normalized = [ob.normalize_clip(c, i + 1) for i, c in enumerate(clips)]
    return ob.build_plan(normalized, params)


class PlanTests(unittest.TestCase):
    def test_groups_by_type_and_month_by_default(self):
        plan = make_plan()
        folders = {a["clip_id"]: a["proposed_bin_folder"]
                   for a in plan["actions"]}
        self.assertEqual(folders["a"], "Vídeo/2026-12")
        self.assertEqual(folders["c"], "Áudio/2026-11")
        self.assertEqual(folders["d"], "Imagem/sem-data")
        self.assertTrue(plan["dry_run"])
        self.assertFalse(plan["summary"]["moves_files"])
        self.assertTrue(all(a["proposed_path"] is None
                            for a in plan["actions"]))

    def test_duration_grouping_and_buckets(self):
        plan = make_plan(group_by=["duration"])
        folders = {a["clip_id"]: a["proposed_bin_folder"]
                   for a in plan["actions"]}
        self.assertEqual(folders["b"], "curta (<10s)")
        self.assertEqual(folders["a"], "longa (1–5min)")
        self.assertEqual(folders["d"], "sem-duração")

    def test_rename_template_index_padding_and_collision_suffix(self):
        plan = make_plan(group_by=["type"],
                         rename_template="{date}_{type}_{index}_{name}",
                         sort_by="name")
        names = [a["proposed_name"] for a in plan["actions"]]
        self.assertTrue(any("_logo" in n for n in names))
        self.assertTrue(any("_001_" in n for n in names))  # index_padding=3
        # com {index} os dois "praia" já ficam únicos, sem colisão
        praia = [a["proposed_name"] for a in plan["actions"]
                 if a["type"] == "video"]
        self.assertEqual(len(set(praia)), 2)
        self.assertEqual(plan["summary"]["collisions_resolved"], 0)
        # sem renomear, os dois "praia" colidem na pasta Vídeo -> sufixo
        plan = make_plan(group_by=["type"])
        praia = sorted(a["proposed_name"] for a in plan["actions"]
                       if a["type"] == "video")
        self.assertEqual(praia, ["praia", "praia (2)"])
        self.assertEqual(plan["summary"]["collisions_resolved"], 1)

    def test_collision_skip_and_error(self):
        plan = make_plan(group_by=["type"], collision_policy="skip")
        self.assertEqual(plan["summary"]["skipped"], 1)
        with self.assertRaises(ob.ValidationError):
            make_plan(group_by=["type"], collision_policy="error")

    def test_filters_and_unknown_param(self):
        plan = make_plan(exclude_types=["image", "audio"])
        self.assertEqual(plan["summary"]["planned"], 2)
        self.assertEqual(plan["summary"]["skipped"], 2)
        with self.assertRaises(ob.ValidationError):
            ob.merge_params({"nao_existe": 1}, {})
        with self.assertRaises(ob.ValidationError):
            make_plan(rename_template="{banana}")
        with self.assertRaises(ob.ValidationError):
            make_plan(duration_thresholds=[60, 10],
                      duration_labels=["a", "b", "c"])

    def test_plan_is_deterministic(self):
        self.assertEqual(make_plan()["plan_id"], make_plan()["plan_id"])
        self.assertNotEqual(make_plan()["plan_id"],
                            make_plan(group_by=["date"])["plan_id"])

    def test_duration_and_date_parsing(self):
        self.assertEqual(ob.parse_duration("1:02:03"), 3723)
        self.assertEqual(ob.parse_duration("2m5s"), 125)
        self.assertIsNone(ob.parse_duration("banana"))
        self.assertEqual(ob.format_duration(95, "compact"), "1m35s")
        self.assertEqual(ob.format_duration(3723, "clock"), "01:02:03")
        self.assertIsNotNone(ob.parse_datetime("20/12/2026"))
        self.assertIsNotNone(ob.parse_datetime(1766000000))


class ApplyTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "praia.mp4").write_bytes(b"fake-video")
        (self.root / "trilha.wav").write_bytes(b"fake-audio")
        self.clips = [
            {"id": "a", "name": "praia", "path": str(self.root / "praia.mp4"),
             "duration_seconds": 95, "recorded_at": "2026-12-20"},
            {"id": "c", "name": "trilha",
             "path": str(self.root / "trilha.wav"),
             "duration_seconds": 210, "recorded_at": "2026-12-20"},
        ]

    def tearDown(self):
        self.tmp.cleanup()

    def test_dry_run_moves_nothing(self):
        plan = make_plan(self.clips, move_files=True)
        self.assertTrue((self.root / "praia.mp4").exists())
        self.assertFalse((self.root / "Vídeo").exists())
        self.assertIsNotNone(plan["actions"][0]["proposed_path"])

    def test_apply_without_confirmation_refuses(self):
        plan = make_plan(self.clips, move_files=True)
        for confirm in (None, "", "token-errado"):
            result, code = ob.apply_plan(plan, confirm)
            self.assertEqual(code, ob.EXIT_CONFIRMATION)
            self.assertFalse(result["applied"])
        self.assertTrue((self.root / "praia.mp4").exists())

    def test_apply_with_confirmation_moves_and_writes_undo(self):
        plan = make_plan(self.clips, move_files=True)
        undo = self.root / "undo.json"
        result, code = ob.apply_plan(plan, plan["plan_id"], str(undo))
        self.assertEqual(code, ob.EXIT_OK, result)
        self.assertEqual(len(result["moved_files"]), 2)
        self.assertTrue((self.root / "Vídeo" / "2026-12" / "praia.mp4")
                        .exists())
        self.assertTrue((self.root / "Áudio" / "2026-12" / "trilha.wav")
                        .exists())
        undo_data = json.loads(undo.read_text(encoding="utf-8"))
        self.assertEqual(len(undo_data["moves"]), 2)
        self.assertEqual(len(result["virtual_bin_changes"]), 2)

    def test_apply_never_overwrites(self):
        plan = make_plan(self.clips, move_files=True)
        dest = self.root / "Vídeo" / "2026-12" / "praia.mp4"
        dest.parent.mkdir(parents=True)
        dest.write_bytes(b"pre-existente")
        result, code = ob.apply_plan(plan, plan["plan_id"],
                                     str(self.root / "undo.json"))
        self.assertEqual(code, ob.EXIT_APPLY_FAILED)
        self.assertTrue((self.root / "praia.mp4").exists())
        self.assertEqual(dest.read_bytes(), b"pre-existente")

    def test_tampered_plan_is_rejected(self):
        plan = make_plan(self.clips, move_files=True)
        plan["actions"][0]["proposed_path"] = str(self.root / "roubado.mp4")
        with self.assertRaises(ob.ValidationError):
            ob.apply_plan(plan, plan["plan_id"])

    def test_apply_virtual_only_plan_moves_no_files(self):
        plan = make_plan(self.clips)  # move_files=False (padrão)
        result, code = ob.apply_plan(plan, plan["plan_id"])
        self.assertEqual(code, ob.EXIT_OK)
        self.assertEqual(result["moved_files"], [])
        self.assertTrue((self.root / "praia.mp4").exists())
        self.assertEqual(len(result["virtual_bin_changes"]), 2)


class CliTests(unittest.TestCase):
    def run_cli(self, *argv, stdin=None):
        return subprocess.run(
            [sys.executable, str(Path(__file__).parent / "organize_bin.py"),
             *argv], capture_output=True, text=True, input=stdin)

    def test_scan_dir_and_stdin_input(self):
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "a.mp4").write_bytes(b"x")
            Path(tmp, "b.txt").write_bytes(b"x")  # não-mídia: ignorado
            proc = self.run_cli("--scan-dir", tmp, "--no-probe-duration")
            self.assertEqual(proc.returncode, 0, proc.stderr)
            plan = json.loads(proc.stdout)
            self.assertEqual(plan["summary"]["total_clips"], 1)

        proc = self.run_cli("--input", "-", "--group-by", "duration",
                            stdin=json.dumps(CLIPS))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(json.loads(proc.stdout)["summary"]["planned"], 4)

    def test_cli_apply_requires_confirm(self):
        with tempfile.TemporaryDirectory() as tmp:
            media = Path(tmp, "praia.mp4")
            media.write_bytes(b"x")
            plan_file = Path(tmp, "plano.json")
            proc = self.run_cli(
                "--input", "-", "--move-files", "--output", str(plan_file),
                stdin=json.dumps([{"id": "a", "name": "praia",
                                   "path": str(media),
                                   "recorded_at": "2026-12-20"}]))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            plan_id = json.loads(plan_file.read_text())["plan_id"]

            proc = self.run_cli("--apply", "--plan", str(plan_file))
            self.assertEqual(proc.returncode, ob.EXIT_CONFIRMATION)
            self.assertTrue(media.exists())

            proc = self.run_cli("--apply", "--plan", str(plan_file),
                                "--confirm", plan_id,
                                "--undo-log", str(Path(tmp, "undo.json")))
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertFalse(media.exists())
            self.assertTrue(
                (Path(tmp) / "Vídeo" / "2026-12" / "praia.mp4").exists())


if __name__ == "__main__":
    unittest.main()
