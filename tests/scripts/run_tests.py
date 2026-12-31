#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
"""Run the Phase 18 script tests:  python3 tests/scripts/run_tests.py [-v]

Exit code is non-zero on any failure/error. Extra arguments are passed to
unittest (e.g. -k silence). Environment:
  MCPLIVE_SCRIPTS_DIR    shipped scripts dir to validate (test_discovery)
  MCPLIVE_SCRIPT_SCHEMA  shipped manifest schema to validate against
"""

import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


def main() -> int:
    loader = unittest.TestLoader()
    suite = loader.discover(str(HERE), pattern="test_*.py", top_level_dir=str(HERE))
    argv = [sys.argv[0], *sys.argv[1:]]
    # unittest.main would rediscover; run the suite directly but keep -v/-k.
    verbosity = 2 if "-v" in argv else 1
    if "-k" in argv:
        pattern = argv[argv.index("-k") + 1]
        suite = unittest.TestSuite(
            test for test in _flatten(suite) if pattern in str(test))
    result = unittest.TextTestRunner(verbosity=verbosity).run(suite)
    return 0 if result.wasSuccessful() else 1


def _flatten(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from _flatten(item)
        else:
            yield item


if __name__ == "__main__":
    sys.exit(main())
