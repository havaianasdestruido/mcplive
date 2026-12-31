# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Tests for mcplive_userscripts. Run: python3 -m unittest discover -s . -v"""

import json
import tempfile
import unittest
from pathlib import Path

import mcplive_userscripts as us


def base_manifest(**overrides):
    data = {
        "manifest_version": 1,
        "id": "cut-silences",
        "name": "Cut silences",
        "description": "Remove silent parts from the timeline.",
        "version": "1.2.0",
        "permissions": ["project.read", "project.edit"],
        "parameters": [
            {"name": "threshold_db", "type": "number", "description": "Silence threshold.",
             "default": -40, "min": -80, "max": 0},
            {"name": "mode", "type": "enum", "description": "Cut style.",
             "choices": ["hard", "pad"], "default": "pad"},
        ],
    }
    data.update(overrides)
    return data


def write_script(root: Path, manifest, entry_source="def run(api, params):\n    pass\n"):
    directory = root / manifest["id"]
    directory.mkdir(parents=True)
    (directory / "manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
    entry = manifest.get("entry", "main.py")
    if ".." not in entry and not entry.startswith("/"):
        target = directory / entry
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(entry_source, encoding="utf-8")
    return directory


class ValidateManifestTest(unittest.TestCase):
    def test_valid(self):
        manifest, errors, _ = us.validate_manifest(base_manifest())
        self.assertEqual(errors, [])
        self.assertEqual(manifest.id, "cut-silences")
        self.assertEqual(len(manifest.parameters), 2)

    def test_unknown_key_is_error(self):  # typo must not slip through
        _, errors, _ = us.validate_manifest(base_manifest(permisions=["network"]))
        self.assertTrue(any("unknown key" in e for e in errors))

    def test_unknown_permission_fails_closed(self):
        _, errors, _ = us.validate_manifest(base_manifest(permissions=["project.read", "root"]))
        self.assertTrue(any("unknown permission" in e for e in errors))

    def test_wrong_manifest_version(self):
        _, errors, _ = us.validate_manifest(base_manifest(manifest_version=99))
        self.assertTrue(any("manifest_version" in e for e in errors))

    def test_unsupported_api_version(self):
        _, errors, _ = us.validate_manifest(base_manifest(api_version=42))
        self.assertTrue(any("api_version" in e for e in errors))

    def test_bad_id_and_version(self):
        _, errors, _ = us.validate_manifest(base_manifest(id="Cut Silences!", version="v1"))
        self.assertTrue(any("'id'" in e for e in errors))
        self.assertTrue(any("'version'" in e for e in errors))

    def test_no_permissions_is_valid_default_deny(self):
        manifest, errors, _ = us.validate_manifest(base_manifest(permissions=[]))
        self.assertEqual(errors, [])
        self.assertEqual(manifest.permissions, ())

    def test_high_risk_flagged(self):
        manifest, _, _ = us.validate_manifest(
            base_manifest(permissions=["project.read", "network", "process.exec"])
        )
        self.assertEqual(set(manifest.high_risk_permissions), {"network", "process.exec"})

    def test_parameter_validation(self):
        bad_params = [
            [{"name": "x", "type": "number", "description": "d", "default": 10, "min": 0, "max": 5}],
            [{"name": "x", "type": "enum", "description": "d", "choices": ["a"], "default": "b"}],
            [{"name": "x", "type": "boolean", "description": "d", "default": "yes"}],
            [{"name": "x", "type": "color", "description": "d", "default": "red"}],
            [{"name": "x", "type": "nope", "description": "d"}],
            [{"name": "Bad Name", "type": "string", "description": "d"}],
            [{"name": "x", "type": "string", "description": "d"},
             {"name": "x", "type": "string", "description": "d"}],
        ]
        for params in bad_params:
            with self.subTest(params=params):
                _, errors, _ = us.validate_manifest(base_manifest(parameters=params))
                self.assertTrue(errors)

    def test_homepage_must_be_https(self):
        _, errors, _ = us.validate_manifest(base_manifest(homepage="http://example.com"))
        self.assertTrue(any("homepage" in e for e in errors))


class LoadAndDiscoverTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def test_load_valid(self):
        script = us.load_script(write_script(self.root, base_manifest()), "user")
        self.assertTrue(script.valid, script.errors)

    def test_id_must_match_directory(self):
        directory = write_script(self.root, base_manifest())
        renamed = self.root / "other-name"
        directory.rename(renamed)
        script = us.load_script(renamed, "user")
        self.assertFalse(script.valid)
        self.assertTrue(any("does not match" in e for e in script.errors))

    def test_entry_traversal_rejected(self):
        for entry in ("../evil.py", "/etc/evil.py", "sub/../../evil.py"):
            with self.subTest(entry=entry):
                directory = write_script(self.root, base_manifest(entry=entry))
                script = us.load_script(directory, "user")
                self.assertFalse(script.valid)
                import shutil

                shutil.rmtree(directory)

    def test_entry_symlink_escape_rejected(self):
        directory = write_script(self.root, base_manifest())
        outside = self.root / "outside.py"
        outside.write_text("pass\n")
        (directory / "main.py").unlink()
        (directory / "main.py").symlink_to(outside)
        script = us.load_script(directory, "user")
        self.assertFalse(script.valid)
        self.assertTrue(any("escapes" in e for e in script.errors))

    def test_broken_json_is_diagnostic_not_crash(self):
        directory = self.root / "broken"
        directory.mkdir()
        (directory / "manifest.json").write_text("{nope", encoding="utf-8")
        result = us.discover([("user", self.root)])
        self.assertEqual(len(result.scripts), 1)
        self.assertFalse(result.scripts[0].valid)

    def test_missing_root_is_diagnostic(self):
        result = us.discover([("user", self.root / "nope")])
        self.assertEqual(result.scripts, [])
        self.assertTrue(result.diagnostics)

    def test_user_shadows_bundled_but_project_never_shadows(self):
        bundled, user, project = (self.root / n for n in ("bundled", "user", "project"))
        for root in (bundled, user, project):
            write_script(root, base_manifest())
        result = us.discover([("bundled", bundled), ("user", user)])
        self.assertEqual(len(result.valid_scripts), 1)
        self.assertEqual(result.valid_scripts[0].origin, "user")
        result = us.discover([("user", user), ("project", project)])
        valid = result.valid_scripts
        self.assertEqual(len(valid), 1)
        self.assertEqual(valid[0].origin, "user")
        rejected = [s for s in result.scripts if not s.valid]
        self.assertTrue(any("may not shadow" in e for s in rejected for e in s.errors))

    def test_symlinked_dir_only_in_user_root(self):
        real = write_script(self.root / "real", base_manifest())
        for origin in ("user", "project"):
            root = self.root / origin
            root.mkdir()
            (root / "cut-silences").symlink_to(real, target_is_directory=True)
            result = us.discover([(origin, root)])
            self.assertEqual(result.scripts[0].valid, origin == "user", origin)


class GrantsAndAuditTest(unittest.TestCase):
    def test_fingerprint_changes_on_escalation(self):
        before, _, _ = us.validate_manifest(base_manifest(permissions=["project.read"]))
        after, _, _ = us.validate_manifest(base_manifest(permissions=["project.read", "network"]))
        self.assertFalse(us.requires_regrant(us.manifest_fingerprint(before), before))
        self.assertTrue(us.requires_regrant(us.manifest_fingerprint(before), after))
        self.assertEqual(
            us.permission_diff(before.permissions, after.permissions),
            {"added": ["network"], "removed": []},
        )

    def test_audit_warns_on_undeclared_capability(self):
        manifest, _, _ = us.validate_manifest(base_manifest(permissions=["project.read"]))
        warnings = us.audit_source("import subprocess, socket\nsubprocess.run(['x'])\n", manifest)
        self.assertTrue(any("process.exec" in w for w in warnings))
        self.assertTrue(any("network" in w for w in warnings))

    def test_audit_quiet_when_declared(self):
        manifest, _, _ = us.validate_manifest(base_manifest(permissions=["process.exec"]))
        self.assertEqual(us.audit_source("import subprocess\n", manifest), [])

    def test_audit_syntax_error(self):
        manifest, _, _ = us.validate_manifest(base_manifest())
        self.assertTrue(us.audit_source("def broken(:\n", manifest))


class CliTest(unittest.TestCase):
    def test_validate_example_and_discover(self):
        example = Path(__file__).parent / "example" / "hello-mcplive"
        self.assertEqual(us.main(["validate", str(example)]), 0)
        self.assertEqual(us.main(["discover", str(example.parent)]), 0)

    def test_validate_invalid_exit_1(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = write_script(Path(tmp), base_manifest(permissions=["root"]))
            self.assertEqual(us.main(["validate", str(directory)]), 1)


if __name__ == "__main__":
    unittest.main()
