# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# The release workflow supplies BIRDCAM_VERSION from the Git tag (without "v").
# Developer/CI builds without this variable retain ESP-IDF's git-describe behavior.
if(DEFINED ENV{BIRDCAM_VERSION} AND NOT "$ENV{BIRDCAM_VERSION}" STREQUAL "")
    set(PROJECT_VER "$ENV{BIRDCAM_VERSION}")
    string(REGEX REPLACE "^v" "" PROJECT_VER "${PROJECT_VER}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)
project(birdcam)
