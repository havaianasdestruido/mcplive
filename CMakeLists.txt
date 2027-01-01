# SPDX-License-Identifier: BSD-2-Clause
# SPDX-FileCopyrightText: Julius Künzel <julius.kuenzel@kde.org>, Jean-Baptiste Mardelle <jb@kdenlive.org>, Alberto Villa <avilla@FreeBSD.org>, Albert Astals Cid <aacid@kde.org>, Vincent Pinon <vpinon@kde.org>, Laurent Montel <montel@kde.org>, Vincent Pinon <vincent.pinon@asygn.com>, Nicolas Carion <french.ebook.lover@gmail.com>

cmake_minimum_required(VERSION 3.16)

# An odd patch version number means development version, while an even one means
# stable release. An additional number can be used for bugfix-only releases.

# KDE Application Version, managed by release script
set (RELEASE_SERVICE_VERSION_MAJOR "27")
set (RELEASE_SERVICE_VERSION_MINOR "03")
set (RELEASE_SERVICE_VERSION_MICRO "70")

set(KDENLIVE_VERSION "${RELEASE_SERVICE_VERSION_MAJOR}.${RELEASE_SERVICE_VERSION_MINOR}.${RELEASE_SERVICE_VERSION_MICRO}")

project(Kdenlive VERSION ${KDENLIVE_VERSION})

include(FeatureSummary)
include(GenerateExportHeader)

# Register CMake options
option(RELEASE_BUILD "Remove Git revision from program version" ON) # To be switched on when releasing.
option(BUILD_TESTING "Build tests" ON)
option(CRASH_AUTO_TEST "Auto-generate testcases upon some crashes (uses RTTR library, needed for fuzzing)" OFF)
option(BUILD_FUZZING "Build fuzzing target" OFF)
option(BUILD_QCH "Build source code documentation in QCH format (for e.g. Qt Assistant, Qt Creator & KDevelop)" OFF)
add_feature_info(QCH ${BUILD_QCH} "Source code documentation in QCH format (for e.g. Qt Assistant, Qt Creator & KDevelop)")
option(BUILD_MCP "Build the native MCP (Model Context Protocol) server" ON)
add_feature_info(MCP ${BUILD_MCP} "Native MCP (Model Context Protocol) server (--mcp)")

# Compiler cache (ccache/sccache): makes incremental rebuilds, branch
# switches and parallel agent build trees mostly cache hits. It only
# wraps the compiler invocation; the produced binary is unchanged.
# An explicitly configured CMAKE_CXX_COMPILER_LAUNCHER always wins, and
# -DUSE_COMPILER_CACHE=OFF disables the auto-detection entirely.
# Note for ccache + the kdenliveLib PCH (src/CMakeLists.txt): export
# CCACHE_SLOPPINESS=pch_defines,time_macros so PCH-using TUs are cached
# instead of always missing.
option(USE_COMPILER_CACHE "Use ccache/sccache as compiler launcher when found" ON)
if(USE_COMPILER_CACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    if(MSVC)
        find_program(KDENLIVE_COMPILER_CACHE NAMES sccache ccache)
    else()
        find_program(KDENLIVE_COMPILER_CACHE NAMES ccache sccache)
    endif()
    if(KDENLIVE_COMPILER_CACHE)
        set(CMAKE_C_COMPILER_LAUNCHER "${KDENLIVE_COMPILER_CACHE}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${KDENLIVE_COMPILER_CACHE}")
        message(STATUS "Compiler cache: ${KDENLIVE_COMPILER_CACHE} (disable with -DUSE_COMPILER_CACHE=OFF)")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # Required for ccache to hash/cache TUs that use a PCH;
            # no effect on generated code.
            add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fpch-preprocess>)
        endif()
    endif()
endif()

# shall we use DBus?
# enabled per default on Linux & BSD systems
set(USE_DBUS_DEFAULT OFF)
if(UNIX AND NOT APPLE AND NOT ANDROID AND NOT HAIKU)
    set(USE_DBUS_DEFAULT ON)
endif()
option(USE_DBUS "Build components using DBus" ${USE_DBUS_DEFAULT})

option(BUILD_DESIGNERPLUGIN "Build plugin for Qt Designer" OFF)

# Minimum versions of main dependencies.
set(MLT_MIN_MAJOR_VERSION 7)
set(MLT_MIN_MINOR_VERSION 42)
set(MLT_MIN_PATCH_VERSION 0)
set(MLT_MIN_VERSION ${MLT_MIN_MAJOR_VERSION}.${MLT_MIN_MINOR_VERSION}.${MLT_MIN_PATCH_VERSION})

# Qt version
set(QT_MIN_VERSION 6.10.0)
set(KF_DEP_VERSION "6.21.0")

find_package(ECM ${KF_DEP_VERSION} REQUIRED CONFIG)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH} ${CMAKE_SOURCE_DIR}/cmake/modules)

if (NOT DEFINED QT_MAJOR_VERSION)
    set(QT_MAJOR_VERSION 6)
endif()

## include ECM Modules
include(KDECompilerSettings NO_POLICY_SCOPE)
include(ECMInstallIcons)
include(KDEInstallDirs)
include(KDECMakeSettings)
include(ECMOptionalAddSubdirectory)
include(ECMMarkNonGuiExecutable)
include(ECMAddAppIcon)
include(ECMQtDeclareLoggingCategory)
include(ECMEnableSanitizers)
include(ECMAddQch)
include(ECMDeprecationSettings)
include(ECMQmlModule)
remove_definitions(-DQT_NO_CAST_FROM_ASCII) # Defined in KDECompilerSettings, but we don't want that yet
if(WIN32)
    # windows.h (included by main.cpp and a few lib sources, and pulled in
    # transitively by Qt/MLT headers) must not define min/max macros: the
    # MCP sources use std::min/std::max and plain min/max identifiers, which
    # break if a unity/PCH translation unit sees windows.h first.
    add_compile_definitions(NOMINMAX)
endif()
if(MSVC)
    # kdenliveLib.dir\Unity\unity_qmlcache_cxx.cxx : fatal error C1128: number of sections exceeded object file format limit: compile with /bigobj
    # /utf-8: sources contain non-ASCII literals/comments (22 files under
    # src/mcp alone); without it MSVC assumes the system codepage (C4819,
    # mangled QStringLiteral text). Qt::Core usually propagates /utf-8, but
    # do not rely on link-interface propagation for every target.
    # add_compile_options instead of appending to the cached CMAKE_CXX_FLAGS,
    # which duplicated the flags on every reconfigure.
    add_compile_options(/bigobj /utf-8)
else()
    # MLT uses variadic macros upstream and hence the build log gets spamed, so disable the warning
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wno-variadic-macros>)
endif()

# KDE Frameworks
if (NOT DEFINED KF_MAJOR)
  set(KF_MAJOR ${QT_MAJOR_VERSION})
endif()

add_definitions(-DTRANSLATION_DOMAIN=\"kdenlive\")
find_package(KF${KF_MAJOR} ${KF_DEP_VERSION}
    REQUIRED COMPONENTS
    I18n
    Archive
    Bookmarks
    Codecs
    CoreAddons
    Config
    ConfigWidgets
    KIO
    WidgetsAddons
    NotifyConfig
    NewStuff
    XmlGui
    Notifications
    GuiAddons
    TextWidgets
    IconThemes
    Solid
    FileMetaData
    Purpose

    OPTIONAL_COMPONENTS
    Crash
    Wallet
)

ecm_set_disabled_deprecation_versions(
    QT ${QT_MIN_VERSION}
    KF ${KF_DEP_VERSION}
)

# Qt targets
find_package(Qt${QT_MAJOR_VERSION}
    REQUIRED COMPONENTS
    Core Widgets
    Svg
    Quick
    QuickControls2
    Concurrent
    QuickWidgets
    Multimedia
    MultimediaWidgets
    NetworkAuth
    SvgWidgets
    Xml
    # Test
)

find_package(KDDockWidgets-qt6 2.4.0 REQUIRED)

if(USE_DBUS)
    find_package(KF${KF_MAJOR} ${KF_DEP_VERSION} REQUIRED COMPONENTS DBusAddons)
    find_package(Qt${QT_MAJOR_VERSION} REQUIRED COMPONENTS DBus)
endif()

# Qt Network backs the MCP Streamable HTTP transport (src/mcp/transport)
# and is linked unconditionally by kdenlive_render (renderer/CMakeLists.txt),
# so find it regardless of BUILD_MCP instead of relying on the NetworkAuth
# component creating the Qt::Network target transitively.
find_package(Qt${QT_MAJOR_VERSION} REQUIRED COMPONENTS Network)
add_definitions(-DQT_NO_CAST_TO_ASCII -DQT_NO_URL_CAST_FROM_STRING)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${Qt${QT_MAJOR_VERSION}Widgets_EXECUTABLE_COMPILE_FLAGS}")

# MLT
find_package(Mlt7 ${MLT_MIN_VERSION} REQUIRED COMPONENTS xml)
set_package_properties(Mlt7 PROPERTIES DESCRIPTION "Multimedia framework"
                URL "https://mltframework.org"
                PURPOSE "Required to do video processing")

# LibAV
find_package(FFmpeg REQUIRED COMPONENTS
    AVFORMAT
    AVCODEC
    SWRESAMPLE
    AVUTIL
)

# OpenTimelineIO

# It is highly recommended to use OTIO 0.18.0 or newer!
# Unfortunately we can not enforce this at the moment because OTIO does not install
# a VersionConfig.cmake file. This should be adjusted once fixed upstream.
# See https://github.com/AcademySoftwareFoundation/OpenTimelineIO/pull/1981
find_package(OpenTimelineIO REQUIRED)
# Work around for header oddity with OTIO and Imath, this is fixed in OTIO 0.18.0
find_package(Imath REQUIRED)
get_target_property(IMATH_INCLUDE_DIRS Imath::Imath INTERFACE_INCLUDE_DIRECTORIES)
include_directories("${IMATH_INCLUDE_DIRS}/Imath")
# < workaround end
set_package_properties(OpenTimelineIO PROPERTIES
    DESCRIPTION "API and interchange format for editorial timeline information"
    URL "http://opentimeline.io/"
    PURPOSE "Required for OpenTimelineIO import and export, at least version 0.18.0 is highly recommended")

# Windows
include(CheckIncludeFiles)
check_include_files(malloc.h HAVE_MALLOC_H)
check_include_files(pthread.h HAVE_PTHREAD_H)
if(WIN32)
    find_package(DrMinGW)
    set(MLT_PREFIX "..")
else()
    set(MLT_PREFIX ${MLT_ROOT_DIR})
endif()

# macOS
if(APPLE)
    set(DATA_INSTALL_PREFIX "")
else()
    set(DATA_INSTALL_PREFIX "/kdenlive")
endif()

# Get current version.
set(KDENLIVE_VERSION_STRING "${KDENLIVE_VERSION}")
if(EXISTS ${CMAKE_SOURCE_DIR}/.git)
  # Probably a Git workspace; determine the revision.
  find_package(Git QUIET)
  if(GIT_FOUND)
    exec_program(${GIT_EXECUTABLE} ${CMAKE_SOURCE_DIR}
	  ARGS "log -n 1 --pretty=format:\"%h\""
      OUTPUT_VARIABLE KDENLIVE_GIT_REVISION)
    message(STATUS "Kdenlive Git revision: ${KDENLIVE_GIT_REVISION}")
    set(KDENLIVE_FULL_VERSION_STRING "${KDENLIVE_VERSION} - rev. ${KDENLIVE_GIT_REVISION}")
  else()
    message(STATUS "Kdenlive Git revision could not be determined")
  endif()
endif()
if(NOT KDENLIVE_FULL_VERSION_STRING)
  set(KDENLIVE_FULL_VERSION_STRING "${KDENLIVE_VERSION}")
endif()

if(CRASH_AUTO_TEST)
  if(BUILD_DESIGNERPLUGIN)
    message(SEND_ERROR "The options CRASH_AUTO_TEST and BUILD_DESIGNERPLUGIN do not work together, disable one of both.")
  endif()
  find_package(RTTR 0.9.6 QUIET)
  if(NOT RTTR_FOUND)
    message(STATUS "RTTR not found on system, will download source and build it")
    include(rttr.CMakeLists.txt)
  endif()
  if(BUILD_FUZZING)
    set(ECM_ENABLE_SANITIZERS fuzzer;address)
  endif()
endif()

set(FFMPEG_SUFFIX "" CACHE STRING "FFmpeg custom suffix")
configure_file(config-kdenlive.h.cmake config-kdenlive.h @ONLY)
set(CMAKE_POSITION_INDEPENDENT_CODE TRUE)

# Sources
add_subdirectory(src)
add_subdirectory(renderer)
# The MCP render tool launches kdenlive_render as a sibling binary;
# building only the mcplive target (the usual dev loop) used to leave
# bin/ without it and every render start failed with an empty
# renderer path (golden 53/54/55).
add_dependencies(mcplive kdenlive_render)
add_subdirectory(thumbnailer)
add_subdirectory(data)

# Install
ki18n_install(po)

if (BUILD_QCH)
    ecm_install_qch_export(
        TARGETS Kdenlive_QCH
        FILE KdenliveQCHTargets.cmake
        DESTINATION "${CMAKE_INSTALL_PREFIX}/lib/cmake/kdenlive"
        COMPONENT Devel
    )
endif()

include(GNUInstallDirs)
install(FILES AUTHORS README.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(DIRECTORY LICENSES DESTINATION ${CMAKE_INSTALL_DOCDIR})

ecm_qt_install_logging_categories(
    EXPORT KDENLIVE
    FILE kdenlive.categories
    DESTINATION ${KDE_INSTALL_LOGGINGCATEGORIESDIR}
)

# Tests
if(BUILD_TESTING)
    add_subdirectory(tests)
    add_subdirectory(benchmark)
    add_subdirectory(appiumtests)
endif()
if(BUILD_FUZZING AND ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang"))
    add_subdirectory(fuzzer)
elseif(BUILD_FUZZING)
    message(STATUS "Fuzzing build was requested but not enabled because compiler is ${CMAKE_CXX_COMPILER_ID} and not Clang")
endif()

feature_summary(WHAT ALL FATAL_ON_MISSING_REQUIRED_PACKAGES)

# pre-commit hook
include(KDEGitCommitHooks)
kde_configure_git_pre_commit_hook(CHECKS CLANG_FORMAT)

