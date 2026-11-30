# Shared build setup for every project in this repo (the tour and each demo's
# standalone build). A project CMakeLists.txt does:
#
#   cmake_minimum_required(VERSION 3.16)
#   include(<repo>/cmake/tab5.cmake)
#   tab5_setup(DEMOS <demo dir> ...)        # or: tab5_setup(ALL_DEMOS)
#   include($ENV{IDF_PATH}/tools/cmake/project.cmake)
#   project(<name>)
#
# What it does:
#   - adds common/ (shared components) and the chosen demo folders as components
#   - limits the build to `main` + those demos (+ what they REQUIRE), so a
#     standalone demo build does not compile everything in the repo
#   - keeps sdkconfig inside the build folder: deleting build/ resets config
#   - config defaults, applied in this order (later wins):
#       <repo>/sdkconfig.defaults, each demo's sdkconfig.defaults,
#       the project's own sdkconfig.defaults, cmake/chiprev-<rev>.defaults,
#       <repo>/sdkconfig.local (untracked)
#   - points the partition table at <repo>/partitions.csv
#   - chip revision: TAB5_CHIP_REV = v1 (default, ESP32-P4 v0.x/v1.x) or v3
#     (v3.x chips). Taken from, first match wins: -DTAB5_CHIP_REV=v3 on the
#     idf.py command line, the environment variable TAB5_CHIP_REV, a line
#     "TAB5_CHIP_REV=v3" in <repo>/tab5.local (untracked). Use one build folder
#     per revision (e.g. -B build-v3); tools/chiprev.py tells which one a board needs.

get_filename_component(TAB5_REPO "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# List demo folders under demos/ (every folder with a CMakeLists.txt, except TEMPLATE).
# CONFIGURE_DEPENDS: a demo folder added later is picked up by the next `idf.py build`.
function(tab5_find_demos out_var)
    file(GLOB _cm LIST_DIRECTORIES false CONFIGURE_DEPENDS "${TAB5_REPO}/demos/*/CMakeLists.txt")
    set(_dirs "")
    foreach(_f ${_cm})
        get_filename_component(_d "${_f}" DIRECTORY)
        get_filename_component(_n "${_d}" NAME)
        if(NOT _n STREQUAL "TEMPLATE")
            list(APPEND _dirs "${_d}")
        endif()
    endforeach()
    list(SORT _dirs)
    set(${out_var} "${_dirs}" PARENT_SCOPE)
endfunction()

# Chip revision family for this build folder: v1 or v3 (see the header).
function(tab5_chip_rev out_var)
    set(_rev "")
    set(_from "")
    if(DEFINED TAB5_CHIP_REV AND NOT TAB5_CHIP_REV STREQUAL "")
        set(_rev "${TAB5_CHIP_REV}")
        set(_from "-DTAB5_CHIP_REV")
    elseif(DEFINED ENV{TAB5_CHIP_REV} AND NOT "$ENV{TAB5_CHIP_REV}" STREQUAL "")
        set(_rev "$ENV{TAB5_CHIP_REV}")
        set(_from "environment variable TAB5_CHIP_REV")
    elseif(EXISTS "${TAB5_REPO}/tab5.local")
        file(STRINGS "${TAB5_REPO}/tab5.local" _l REGEX "^[ \t]*TAB5_CHIP_REV[ \t]*=")
        if(_l)
            list(GET _l 0 _l)
            string(REGEX REPLACE "^[ \t]*TAB5_CHIP_REV[ \t]*=[ \t]*([A-Za-z0-9]*).*$" "\\1" _rev "${_l}")
            set(_from "tab5.local")
        endif()
    endif()
    if(_rev STREQUAL "")
        set(_rev "v1")
        set(_from "default")
    endif()
    string(TOLOWER "${_rev}" _rev)
    if(_rev STREQUAL "1")
        set(_rev "v1")
    elseif(_rev STREQUAL "3")
        set(_rev "v3")
    endif()
    if(NOT _rev STREQUAL "v1" AND NOT _rev STREQUAL "v3")
        message(FATAL_ERROR "TAB5_CHIP_REV must be v1 or v3 (got '${_rev}' from ${_from}).")
    endif()
    # sdkconfig is made once per build folder: refuse to silently keep the other revision.
    set(_cfg "${CMAKE_BINARY_DIR}/sdkconfig")
    if(DEFINED SDKCONFIG)
        set(_cfg "${SDKCONFIG}")
    endif()
    if(EXISTS "${_cfg}")
        file(STRINGS "${_cfg}" _sel REGEX "^CONFIG_ESP32P4_SELECTS_REV_LESS_V3=y")
        if(_sel)
            set(_have "v1")
        else()
            set(_have "v3")
        endif()
        if(NOT _have STREQUAL _rev)
            message(FATAL_ERROR
                "This build folder (${CMAKE_BINARY_DIR}) was set up for ESP32-P4 ${_have} chips, "
                "but TAB5_CHIP_REV is ${_rev} (${_from}). Use a separate build folder for each "
                "revision (idf.py -B build-${_rev} ...) or run idf.py fullclean first.")
        endif()
    endif()
    message(STATUS "Tab5 chip revision family: ${_rev} (${_from})")
    set(${out_var} "${_rev}" PARENT_SCOPE)
endfunction()

macro(tab5_setup)
    cmake_parse_arguments(_T5 "ALL_DEMOS" "" "DEMOS" ${ARGN})
    set(_t5_demos ${_T5_DEMOS})
    if(_T5_ALL_DEMOS)
        tab5_find_demos(_t5_demos)
    endif()

    set(EXTRA_COMPONENT_DIRS "${TAB5_REPO}/common" ${_t5_demos})
    set(COMPONENTS main)
    set(TAB5_DEMO_NAMES "")
    foreach(_d ${_t5_demos})
        get_filename_component(_n "${_d}" NAME)
        list(APPEND COMPONENTS ${_n})
        list(APPEND TAB5_DEMO_NAMES ${_n})
    endforeach()
    message(STATUS "Tab5 demos in this build: ${TAB5_DEMO_NAMES}")

    if(NOT DEFINED SDKCONFIG)
        set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
    endif()

    set(SDKCONFIG_DEFAULTS "${TAB5_REPO}/sdkconfig.defaults")
    foreach(_d ${_t5_demos})
        if(EXISTS "${_d}/sdkconfig.defaults")
            list(APPEND SDKCONFIG_DEFAULTS "${_d}/sdkconfig.defaults")
        endif()
    endforeach()
    if(EXISTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")
        list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/sdkconfig.defaults")
    endif()
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/sdkconfig.paths" @ONLY CONTENT
        "CONFIG_PARTITION_TABLE_CUSTOM=y\nCONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"@TAB5_REPO@/partitions.csv\"\n")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_BINARY_DIR}/sdkconfig.paths")
    tab5_chip_rev(_t5_rev)
    list(APPEND SDKCONFIG_DEFAULTS "${TAB5_REPO}/cmake/chiprev-${_t5_rev}.defaults")
    if(EXISTS "${TAB5_REPO}/sdkconfig.local")
        list(APPEND SDKCONFIG_DEFAULTS "${TAB5_REPO}/sdkconfig.local")
    endif()
endmacro()
