cmake_minimum_required(VERSION 3.16)

# Single source of truth for the project version is the root VERSION file.
file(READ "${CMAKE_CURRENT_LIST_DIR}/../VERSION" PROJECT_VER)
string(STRIP "${PROJECT_VER}" PROJECT_VER)
# Re-run CMake when VERSION changes so incremental builds pick it up.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_LIST_DIR}/../VERSION")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(ups_monitor)
