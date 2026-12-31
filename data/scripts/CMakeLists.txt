# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: Jean-Baptiste Mardelle <jb@kdenlive.org>

add_subdirectory(_template)
add_subdirectory(applet-extract-audio)
add_subdirectory(applet-loudnorm)
add_subdirectory(applet-scene-cut)
add_subdirectory(applet-thumbnail)
add_subdirectory(applets-cli)
add_subdirectory(applets-wizard)
add_subdirectory(artcraft-bridge)
add_subdirectory(auto-captions)
add_subdirectory(automask)
add_subdirectory(batch-fades)
add_subdirectory(burn-in-subtitles)
add_subdirectory(chroma-key)
add_subdirectory(clip-speed)
add_subdirectory(cut-on-beat)
add_subdirectory(cut-silences)
add_subdirectory(normalize-loudness)
add_subdirectory(organize-bin)
add_subdirectory(reframe-aspect)
add_subdirectory(reframe-face)
add_subdirectory(split-scenes)
add_subdirectory(track-object)
add_subdirectory(timelapse-speed)
add_subdirectory(userscripts)
add_subdirectory(vosk)
add_subdirectory(whisper)

INSTALL(FILES 
    checkpackages.py
    otiointerface.py
    checkgpu.py
    generate_transition_previews.py

DESTINATION ${KDE_INSTALL_DATADIR}${DATA_INSTALL_PREFIX}/scripts)
