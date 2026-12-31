# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Discovery of the *shipped* ready-made scripts.

The reference fixtures prove the contract; this module validates whatever
the library actually ships. Point MCPLIVE_SCRIPTS_DIR at the shipped
scripts directory (and optionally MCPLIVE_SCRIPT_SCHEMA at the shipped
schema): every manifest found there must validate and every entrypoint
must exist. Without the env var it scans the repo tree; if the library
has not landed yet the test skips and says so, instead of passing on
fixtures and pretending the real scripts were checked.
"""

import os
import unittest
from pathlib import Path

from support import (REPO_ROOT, discover_manifests, load_json, schema_path,
                     validate_manifest)


class TestShippedScripts(unittest.TestCase):
    def test_shipped_manifests_validate(self):
        env_dir = os.environ.get("MCPLIVE_SCRIPTS_DIR")
        root = Path(env_dir) if env_dir else REPO_ROOT
        manifests = discover_manifests(root)
        if not manifests:
            if env_dir:
                self.fail(f"MCPLIVE_SCRIPTS_DIR={env_dir} contains no "
                          "manifest.json / *.manifest.json")
            self.skipTest("no shipped script manifests in the tree yet "
                          "(searched repo root, fixtures excluded); set "
                          "MCPLIVE_SCRIPTS_DIR once the library lands")
        schema = load_json(schema_path())
        seen_ids = {}
        for path in manifests:
            with self.subTest(manifest=str(path)):
                manifest = load_json(path)
                errors = validate_manifest(manifest, schema,
                                           base_dir=path.parent)
                self.assertEqual(errors, [], f"{path}: {errors}")
                other = seen_ids.get(manifest.get("id"))
                self.assertIsNone(
                    other,
                    f"duplicate script id {manifest.get('id')!r}: "
                    f"{other} and {path}")
                seen_ids[manifest.get("id")] = path


if __name__ == "__main__":
    unittest.main()
