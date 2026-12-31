# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

# Fase 18: Python scripts inside the editor. Runner core (a01) plus
# the scripts dialog (a12: list, parameter form, log, apply-as-one-
# undo-step); MCP exposure and the bundled library build on top.
# Sources are appended to kdenlive_SRCS in the parent scope, following
# the pattern of the other src/ subdirectories.

list(APPEND kdenlive_SRCS
    scripts/scriptrunner.cpp
    scripts/scriptsdialog.cpp
)

set(kdenlive_SRCS ${kdenlive_SRCS} PARENT_SCOPE)
