# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# Add this line to disable the specific warning
add_compile_options(-Wno-missing-field-initializers)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# "Trim" the build. Include the minimal set of components, main, and anything it depends on.
idf_build_set_property(MINIMAL_BUILD ON)

set(PROJECT_VER "2.6.0")
# CaccaGotchi: allow the emulator OTA tests to build "newer" firmware versions
if(DEFINED ENV{CACCAGOTCHI_PROJECT_VER})
    set(PROJECT_VER "$ENV{CACCAGOTCHI_PROJECT_VER}")
endif()
project(xiaozhi)

# CaccaGotchi: esp-tflite-micro builds with -O3; optimize it for size instead
# (the heavy math is in esp-nn, which keeps its own flags).
if(TARGET __idf_espressif__esp-tflite-micro)
    target_compile_options(__idf_espressif__esp-tflite-micro PRIVATE -Os)
    message(STATUS "CaccaGotchi: esp-tflite-micro built with -Os")
endif()
