# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Manifest validation against the schema + semantic rules.

Valid fixtures must pass cleanly; each mutation below breaks exactly one
rule and must be rejected with an error naming the offending field — the
editor UI and the MCP layer both rely on that to teach the user/agent how
to fix a broken script instead of failing obscurely at run time.
"""

import copy
import json
import unittest

from support import (REFERENCE_SCRIPTS, VALID_MANIFESTS, have_jsonschema,
                     load_json, schema_path, semantic_errors,
                     validate_manifest)


class ManifestTestBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.schema = load_json(schema_path())
        cls.valid = {p.stem: load_json(p)
                     for p in sorted(VALID_MANIFESTS.glob("*.json"))}
        assert cls.valid, "no valid manifest fixtures found"

    def errors(self, manifest, base_dir=REFERENCE_SCRIPTS):
        return validate_manifest(manifest, self.schema, base_dir)

    def mutated(self, stem="silence-cut"):
        return copy.deepcopy(self.valid[stem])

    def assertRejected(self, manifest, needle):
        errors = self.errors(manifest)
        self.assertTrue(errors, f"manifest was accepted, expected rejection ({needle})")
        self.assertTrue(any(needle in e for e in errors),
                        f"no error mentioning {needle!r} in {errors}")


class TestValidManifests(ManifestTestBase):
    def test_fixture_manifests_are_valid(self):
        for stem, manifest in self.valid.items():
            with self.subTest(manifest=stem):
                self.assertEqual(self.errors(manifest), [])

    def test_ids_are_unique_across_fixtures(self):
        ids = [m["id"] for m in self.valid.values()]
        self.assertEqual(len(ids), len(set(ids)))

    def test_every_parameter_is_documented(self):
        # Phase 18: "bastante documentação" — every parameter of a
        # ready-made script must explain itself in the UI.
        for stem, manifest in self.valid.items():
            for param in manifest["parameters"]:
                with self.subTest(manifest=stem, param=param["name"]):
                    self.assertGreaterEqual(len(param["description"]), 20)

    def test_schema_itself_is_a_valid_json_schema(self):
        if not have_jsonschema():
            self.skipTest("jsonschema not installed; fallback validator in use")
        import jsonschema
        jsonschema.validators.validator_for(self.schema).check_schema(self.schema)


class TestInvalidManifests(ManifestTestBase):
    def test_missing_required_field(self):
        m = self.mutated(); del m["entrypoint"]
        self.assertRejected(m, "entrypoint")

    def test_unknown_top_level_field(self):
        m = self.mutated(); m["surprise"] = True
        self.assertRejected(m, "surprise")

    def test_id_must_be_kebab_case(self):
        for bad in ("Silence Cut", "silence_cut", "-silence", "silence--cut", ""):
            with self.subTest(id=bad):
                m = self.mutated(); m["id"] = bad
                self.assertRejected(m, "id")

    def test_version_must_be_semver(self):
        for bad in ("1.0", "v1.0.0", "latest", "1.0.0.0"):
            with self.subTest(version=bad):
                m = self.mutated(); m["version"] = bad
                self.assertRejected(m, "version")

    def test_entrypoint_traversal_and_absolute_paths_rejected(self):
        for bad in ("../evil.py", "sub/../../evil.py", "/etc/evil.py",
                    "silence_cut.txt", "silence_cut"):
            with self.subTest(entrypoint=bad):
                m = self.mutated(); m["entrypoint"] = bad
                self.assertRejected(m, "entrypoint")

    def test_entrypoint_must_exist(self):
        m = self.mutated(); m["entrypoint"] = "does_not_exist.py"
        self.assertRejected(m, "entrypoint")

    def test_unknown_permission_rejected(self):
        m = self.mutated(); m["permissions"] = ["read_media", "root_shell"]
        self.assertRejected(m, "permissions")

    def test_parameter_without_description_rejected(self):
        m = self.mutated(); m["parameters"][0]["description"] = ""
        self.assertRejected(m, "description")

    def test_parameter_unknown_type_rejected(self):
        m = self.mutated(); m["parameters"][0]["type"] = "slider"
        self.assertRejected(m, "type")

    def test_enum_parameter_requires_choices(self):
        m = self.mutated("reframe-follow")
        del m["parameters"][0]["choices"]
        self.assertRejected(m, "choices")

    def test_non_numeric_parameter_must_not_have_min_max(self):
        m = self.mutated("reframe-follow")
        m["parameters"][0]["min"] = 0
        self.assertRejected(m, "min")

    def test_default_outside_range_rejected(self):
        m = self.mutated(); m["parameters"][0]["default"] = 10  # threshold_db max 0
        self.assertRejected(m, "threshold_db")

    def test_default_wrong_type_rejected(self):
        m = self.mutated(); m["parameters"][0]["default"] = "loud"
        self.assertRejected(m, "threshold_db")
        m = self.mutated(); m["parameters"][0]["default"] = True  # bool is not number
        self.assertRejected(m, "threshold_db")

    def test_enum_default_must_be_a_choice(self):
        m = self.mutated("reframe-follow")
        m["parameters"][0]["default"] = "21:9"
        self.assertRejected(m, "target_aspect")

    def test_min_greater_than_max_rejected(self):
        m = self.mutated()
        m["parameters"][0]["min"], m["parameters"][0]["max"] = 0, -80
        self.assertRejected(m, "threshold_db")

    def test_duplicate_parameter_names_rejected(self):
        m = self.mutated()
        m["parameters"].append(copy.deepcopy(m["parameters"][0]))
        self.assertRejected(m, "duplicate")

    def test_example_with_unknown_parameter_rejected(self):
        m = self.mutated()
        m["examples"][0]["parameters"]["nope"] = 1
        self.assertRejected(m, "nope")

    def test_example_value_out_of_range_rejected(self):
        m = self.mutated()
        m["examples"][0]["parameters"]["threshold_db"] = 42
        self.assertRejected(m, "threshold_db")

    def test_manifest_must_be_a_json_object(self):
        errors = validate_manifest(["not", "an", "object"], self.schema)
        self.assertTrue(errors)

    def test_semantic_layer_alone_catches_range_errors(self):
        # Even if a future shipped schema is looser, the semantic layer
        # (shared by UI/MCP parameter checking) must still reject these.
        m = self.mutated(); m["parameters"][0]["default"] = 999
        self.assertTrue(semantic_errors(m))


class TestManifestRoundTrip(ManifestTestBase):
    def test_defaults_form_a_valid_parameter_set(self):
        # The UI's initial state = manifest defaults; they must be exactly
        # the parameters declared, nothing missing, nothing extra.
        for stem, manifest in self.valid.items():
            with self.subTest(manifest=stem):
                defaults = {p["name"]: p["default"]
                            for p in manifest["parameters"]}
                self.assertEqual(set(defaults),
                                 {p["name"] for p in manifest["parameters"]})
                json.dumps(defaults)  # must stay JSON-serialisable for MCP


if __name__ == "__main__":
    unittest.main()
