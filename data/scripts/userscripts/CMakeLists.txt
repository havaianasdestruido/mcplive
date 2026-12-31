# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 mcplive contributors

# Phase 18 user scripts: discovery/manifest/permission reference module
# plus a bundled example script. The example doubles as the "bundled"
# origin root content the editor discovers out of the box.
INSTALL(FILES
    mcplive_userscripts.py
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/userscripts)

INSTALL(DIRECTORY example/hello-mcplive
    DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/userscripts/bundled)
