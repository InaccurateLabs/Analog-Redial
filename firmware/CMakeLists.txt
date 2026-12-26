# ESP32-C6 Rotary Phone Gateway firmware
# Pinned to ESP-IDF v5.2.8 (target esp32c6) -- see IDF_PINNED_VERSION below.
cmake_minimum_required(VERSION 3.16)

# Regenerate version.txt fresh every configure with a clean git describe,
# restricted to real "vX.Y.Z" tags via --match -- this repo has none (see
# `git tag -l`), so it always falls through to --always's plain short-hash
# behavior instead. Deliberately NOT project.cmake's own default a few
# lines down ("git describe --always --tags --dirty", no --match): this
# repo has real annotated tags left over from an "archive/<branch> tag
# before deleting the branch" workflow (archive/freepbx-voip-provisioner,
# archive/record-and-callback) that are reachable from HEAD and much
# closer than any actual release tag would ever be, so the stock command
# picks one of THOSE as "the version" -- confirmed showing up, truncated
# to esp_app_desc_t's 32-byte field, as the web UI's Firmware card Version
# value. version.txt (checked by project.cmake below, before it falls
# back to running git describe itself) is the intended override point for
# exactly this -- see its own doc comment there. Gitignored: this file is
# build output, not something to commit.
find_package(Git QUIET)
if(GIT_EXECUTABLE)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --always --dirty --match "v*"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_VERSION_STRING
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(GIT_VERSION_STRING)
        file(WRITE "${CMAKE_CURRENT_SOURCE_DIR}/version.txt" "${GIT_VERSION_STRING}")
    endif()
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Every dev machine must build with the same ESP-IDF: a different version
# regenerates the tracked sdkconfig (header, CONFIG_SOC_* lines, ...) and it
# shows up as a modified file with no real setting changed -- this laptop
# (5.2.0) vs. the work machine (5.2.8) did exactly that until 2026-09-28.
# A warning, not an error, so a deliberate upgrade can still be tried.
set(IDF_PINNED_VERSION "5.2.8")
set(IDF_ACTUAL_VERSION "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}")
if(NOT IDF_ACTUAL_VERSION VERSION_EQUAL IDF_PINNED_VERSION)
    message(WARNING "ESP-IDF ${IDF_ACTUAL_VERSION} in use, but this project is pinned to "
        "v${IDF_PINNED_VERSION}. Building will rewrite firmware/sdkconfig -- don't commit "
        "that. See firmware/README.md to switch versions.")
endif()

# snprintf() into a buffer that might be too small for the longest possible
# string is a warning, not an error: the code relies on snprintf trimming
# safely. Only the size-optimized (-Os) 8 MB builds run this analysis deeply
# enough to report it, so with it an error those images wouldn't build.
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=format-truncation" APPEND)

project(rotary_phone_gateway)

# SPIFFS picks which block to clean by score: 5 points per deleted page (75 at
# most) plus 50 for every erase since the block was last used. Its erase count is
# one running number for the whole file system, so age always wins and it cleans
# the oldest block even when that is full of live data: once everything has been
# written once, a save takes 8-16x the writes (1-10 KB/s) and can fail as "full"
# with megabytes still to reclaim. Weight 0 makes it pick the emptiest block.
# ESP-IDF has no setting for this, so the build uses a copy of its header with
# that one number changed. The format on flash is the same.
set(SPIFFS_CFG_SRC "$ENV{IDF_PATH}/components/spiffs/include/spiffs_config.h")
set(SPIFFS_CFG_DIR "${CMAKE_BINARY_DIR}/spiffs_config")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SPIFFS_CFG_SRC}")
file(READ "${SPIFFS_CFG_SRC}" SPIFFS_CFG)
string(REGEX REPLACE "(#define SPIFFS_GC_HEUR_W_ERASE_AGE +)\\(50\\)" "\\1(0)" SPIFFS_CFG_NEW "${SPIFFS_CFG}")
if(SPIFFS_CFG_NEW STREQUAL SPIFFS_CFG)
    message(FATAL_ERROR "SPIFFS_GC_HEUR_W_ERASE_AGE (50) not found in ${SPIFFS_CFG_SRC}: "
        "ESP-IDF changed, see the comment above this check in CMakeLists.txt")
endif()
file(CONFIGURE OUTPUT "${SPIFFS_CFG_DIR}/spiffs_config.h" CONTENT "${SPIFFS_CFG_NEW}" @ONLY)
idf_component_get_property(spiffs_lib spiffs COMPONENT_LIB)
target_include_directories(${spiffs_lib} BEFORE PRIVATE "${SPIFFS_CFG_DIR}")
