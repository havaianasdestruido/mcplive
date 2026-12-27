# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: Jean-Baptiste Mardelle <jb@kdenlive.org>, Julius Künzel <julius.kuenzel@kde.org>, Eric Jiang <erjiang@alumni.iu.edu>, Vincent Pinon <vincent.pinon@asygn.com>

include_directories(..)
set(TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR})
configure_file(tests_definitions.h.in tests_definitions.h)
kde_enable_exceptions()

set(KdenliveTest_SOURCES
    avcurvetest.cpp
    audiocorrelationtest.cpp
    audiolevelstasktest.cpp
    bintest.cpp
    cachetest.cpp
    colorscopestest.cpp
    compositiontest.cpp
    dataqueuetest.cpp
    documenttest.cpp
    effectstest.cpp
    effectsgrouptest.cpp
    ffttoolstest.cpp
    filetest.cpp # codespell:ignore filetest
    gradienteditwidgettest.cpp
    groupstest.cpp
    hidetest.cpp
    keyframetest.cpp
    markertest.cpp
    mixtest.cpp
    modeltest.cpp
    movetest.cpp
    nestingtest.cpp
    projectpathstest.cpp
    otiotest.cpp
    regressions.cpp
    rendermodeltest.cpp
    renderservertest.cpp
    replacetest.cpp
    selectionstatetest.cpp
    sequencetest.cpp
    snaptest.cpp
    spacertest.cpp
    subtitlestest.cpp
    timelinepreviewtest.cpp
    timelinepreviewtestb.cpp
    timewarptest.cpp
    titlertest.cpp
    treetest.cpp
    trimmingtest.cpp
    utilstest.cpp
    wavwritertest.cpp
)

include(ECMAddTests)

# Shared test library
add_library(kdenliveTestSupport OBJECT TestMain.cpp test_utils.cpp abortutil.cpp)
target_link_libraries(kdenliveTestSupport PRIVATE kdenliveLib)
set_property(TARGET kdenliveTestSupport PROPERTY CXX_STANDARD 14)
target_compile_definitions(kdenliveTestSupport PRIVATE QT_FORCE_ASSERTS)

foreach(_source ${KdenliveTest_SOURCES})
  get_filename_component(_targetname ${_source} NAME_WE)
  ecm_add_test(
      ${_source}
      TEST_NAME ${_targetname}
      LINK_LIBRARIES kdenliveTestSupport kdenliveLib
  )
  set_property(TARGET ${_targetname} PROPERTY CXX_STANDARD 14)
endforeach()

target_sources(timelinepreviewtest PRIVATE timelinepreviewmonitor.cpp)
target_sources(timelinepreviewtestb PRIVATE timelinepreviewmonitor.cpp)

# MCP Phase 0+1 contract test. Registered only once the src/mcp/ headers are
# integrated (and BUILD_MCP, when defined, is not OFF), so a tree without
# the MCP module still configures and builds. Unlike the tests above it is
# C++17: the MCP contract headers use std::optional.
set(_mcptest_enabled TRUE)
if(DEFINED BUILD_MCP AND NOT BUILD_MCP)
  set(_mcptest_enabled FALSE)
endif()
if(_mcptest_enabled
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../src/mcp/mcpserver.h"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../src/mcp/session/idregistry.h"
   AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../src/mcp/tools/toolregistry.h")
  ecm_add_test(
      mcptest.cpp
      TEST_NAME mcptest
      LINK_LIBRARIES kdenliveTestSupport kdenliveLib
  )
  set_property(TARGET mcptest PROPERTY CXX_STANDARD 17)
endif()
