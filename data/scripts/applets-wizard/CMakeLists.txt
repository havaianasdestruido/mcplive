# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 MCPLive contributors

INSTALL(DIRECTORY mcplive_applets
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/applets-wizard
    FILES_MATCHING PATTERN "*.py")
INSTALL(FILES README.md
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/applets-wizard)
