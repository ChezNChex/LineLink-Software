# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=missing-field-initializers" APPEND)
# PDLS headers use #warning, which -Werror would make fatal in any including component
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=cpp" APPEND)
project(LineLink)
