# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 MCPLive contributors

INSTALL(FILES
    normalize_loudness.py
    manifest.json
    README.md
    examples/clips.example.json

DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/normalize-loudness)
