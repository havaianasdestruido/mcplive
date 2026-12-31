# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 MCPLive contributors

INSTALL(DIRECTORY framework type-a type-b1 type-b2
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/applets-cli
    FILES_MATCHING PATTERN "*.py" PATTERN "*.md" PATTERN "*.json")
