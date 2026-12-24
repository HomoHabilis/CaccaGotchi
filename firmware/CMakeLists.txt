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
# Appending -Os is not enough (its -O3 lands after ours), so rewrite it.
if(TARGET __idf_espressif__esp-tflite-micro)
    get_target_property(caccagotchi_tflm_opts __idf_espressif__esp-tflite-micro COMPILE_OPTIONS)
    list(TRANSFORM caccagotchi_tflm_opts REPLACE "-O3" "-Os")
    set_target_properties(__idf_espressif__esp-tflite-micro PROPERTIES COMPILE_OPTIONS "${caccagotchi_tflm_opts}")
    message(STATUS "CaccaGotchi: esp-tflite-micro built with -Os")
endif()

# CaccaGotchi: LVGL's QR code widget (CONFIG_LV_USE_QRCODE) and esp_emote_gfx
# each carry a copy of the same QR code generator, which do not link together:
# LVGL's gets names of its own.
if(CONFIG_LV_USE_QRCODE AND TARGET __idf_lvgl__lvgl)
    foreach(name calcSegmentBufferSize encodeBinary encodeSegments encodeSegmentsAdvanced encodeText
                 getMinFitVersion getModule getSize isAlphanumeric isNumeric makeAlphanumeric makeBytes
                 makeEci makeNumeric version2size)
        target_compile_definitions(__idf_lvgl__lvgl PRIVATE qrcodegen_${name}=lv_qrcodegen_${name})
    endforeach()
endif()
