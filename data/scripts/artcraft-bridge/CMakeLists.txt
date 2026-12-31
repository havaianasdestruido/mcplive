# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 MCPLive contributors

INSTALL(DIRECTORY mcplive_artcraft
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/artcraft-bridge
    FILES_MATCHING PATTERN "*.py" PATTERN "*.json")
INSTALL(FILES README.md
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/artcraft-bridge)
