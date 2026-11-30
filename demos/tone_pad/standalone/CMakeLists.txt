# Standalone build of just this demo (the folder above this one).
#   idf.py -C demos/<name>/standalone build flash monitor
# This file is identical in every demo: copy it unchanged.
cmake_minimum_required(VERSION 3.16)
get_filename_component(DEMO_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
get_filename_component(DEMO_NAME "${DEMO_DIR}" NAME)
include(${DEMO_DIR}/../../cmake/tab5.cmake)
tab5_setup(DEMOS ${DEMO_DIR})
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(${DEMO_NAME})
