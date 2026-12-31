# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: 2026 mcplive contributors

# Modelo de script novo (Fase 18). Ainda NÃO ligado ao build: quem
# integrar adiciona `add_subdirectory(_template)` em
# data/scripts/CMakeLists.txt (ver README.md desta pasta). Manter fora
# do build por enquanto evita conflito com os demais scripts da fase
# que editam o CMakeLists compartilhado em paralelo.
INSTALL(FILES
    script.py
    README.md
DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts/_template)
