# The tour: one firmware with every demo under demos/ and a touch menu.
# Build:  idf.py -C tour build      Flash: idf.py -C tour -p PORT flash
cmake_minimum_required(VERSION 3.16)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/tab5.cmake)
tab5_setup(ALL_DEMOS)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(tab5_tour)
