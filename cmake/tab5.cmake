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
#       the project's own sdkconfig.defaults, <repo>/sdkconfig.local (untracked)
#   - points the partition table at <repo>/partitions.csv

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
    if(EXISTS "${TAB5_REPO}/sdkconfig.local")
        list(APPEND SDKCONFIG_DEFAULTS "${TAB5_REPO}/sdkconfig.local")
    endif()
endmacro()
