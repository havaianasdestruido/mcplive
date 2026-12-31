# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: MCPLive contributors
#
# Phase 18 editor-script tests (pure Python, synthetic media via ffmpeg).
# Not wired into the build yet: the integrator adds, in tests/CMakeLists.txt,
#   add_subdirectory(scripts)
# ffmpeg/ffprobe are required at run time for the media tests; those tests
# skip (loudly, via unittest skip) when ffmpeg is absent.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME scriptstests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_tests.py -v)
    set_tests_properties(scriptstests PROPERTIES TIMEOUT 300)
endif()
