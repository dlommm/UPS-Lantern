cmake_minimum_required(VERSION 3.16)

# Single source of truth for the project version is the root VERSION file.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../VERSION" PROJECT_VER)
string(STRIP "${PROJECT_VER}" PROJECT_VER)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ups_monitor)
