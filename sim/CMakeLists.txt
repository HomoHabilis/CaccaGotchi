# CaccaGotchi simulator: the pet UI compiled to WebAssembly.
#
#   emcmake cmake -B build -DLVGL_DIR=/path/to/lvgl   (LVGL v9.5.0)
#   cmake --build build
#
# Output: build/caccagotchi.js + caccagotchi.wasm, copied next to web/.
cmake_minimum_required(VERSION 3.16)
project(caccagotchi_sim C CXX)

set(LVGL_DIR "" CACHE PATH "LVGL v9.5 source tree")
if(NOT LVGL_DIR)
  include(FetchContent)
  FetchContent_Declare(lvgl GIT_REPOSITORY https://github.com/lvgl/lvgl.git GIT_TAG v9.5.0 GIT_SHALLOW TRUE)
  FetchContent_GetProperties(lvgl)
  if(NOT lvgl_POPULATED)
    FetchContent_Populate(lvgl)
  endif()
  set(LVGL_DIR ${lvgl_SOURCE_DIR})
endif()

file(GLOB_RECURSE LVGL_SRC ${LVGL_DIR}/src/*.c)
add_library(lvgl STATIC ${LVGL_SRC})
target_include_directories(lvgl PUBLIC ${LVGL_DIR} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(lvgl PUBLIC LV_CONF_INCLUDE_SIMPLE)
target_compile_options(lvgl PRIVATE -Os -w)

set(PET_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../pet)
add_executable(caccagotchi sim_main.c ${PET_DIR}/src/pet.c ${PET_DIR}/src/pet_gfx.c ${PET_DIR}/src/pet_ui.c ${PET_DIR}/src/pet_font.c)
# Shown as the "version" on the settings page (pages.yml passes the commit)
set(SIM_VERSION "sim" CACHE STRING "Version shown by the simulator")
target_compile_definitions(caccagotchi PRIVATE SIM_VERSION="${SIM_VERSION}")
target_include_directories(caccagotchi PRIVATE ${PET_DIR}/include)
target_compile_options(caccagotchi PRIVATE -Os -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(caccagotchi lvgl)

if(EMSCRIPTEN)
  target_link_options(caccagotchi PRIVATE
    -sMODULARIZE=1 -sEXPORT_NAME=CaccaGotchi -sENVIRONMENT=web
    -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=16MB
    "-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap','HEAPU8','UTF8ToString']"
    -Os)
  add_custom_command(TARGET caccagotchi POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE_DIR:caccagotchi>/caccagotchi.js $<TARGET_FILE_DIR:caccagotchi>/caccagotchi.wasm ${CMAKE_CURRENT_SOURCE_DIR}/web/)
else()
  target_link_libraries(caccagotchi m)
endif()

# ---- Wake word: the firmware's microWakeWord detector, unchanged ----------
# Needs the same libraries the firmware gets from the component registry:
#   -DTFLM_DIR=<espressif/esp-tflite-micro v1.4.4>
#   -DMSF_DIR=<esphome-libs/esp-micro-speech-features v1.2.3>
# Web: mww.js + mww.wasm next to web/ (the page's microphone test).
# Native: mww_sim model.tflite audio.raw, a command line check.
set(TFLM_DIR "" CACHE PATH "esp-tflite-micro source tree")
set(MSF_DIR "" CACHE PATH "esp-micro-speech-features source tree")
if(TFLM_DIR AND MSF_DIR)
  set(TFM ${TFLM_DIR}/tensorflow/lite/micro)
  set(TFLM_SRC
    ${TFM}/debug_log.cc ${TFM}/flatbuffer_conversions.cc ${TFM}/flatbuffer_utils.cc
    ${TFM}/memory_helpers.cc ${TFM}/micro_allocation_info.cc ${TFM}/micro_allocator.cc
    ${TFM}/micro_common.cc ${TFM}/micro_context.cc ${TFM}/micro_interpreter_context.cc
    ${TFM}/micro_interpreter_graph.cc ${TFM}/micro_interpreter.cc ${TFM}/micro_log.cc
    ${TFM}/micro_op_resolver.cc ${TFM}/micro_profiler.cc ${TFM}/micro_resource_variable.cc
    ${TFM}/micro_time.cc ${TFM}/micro_utils.cc ${TFM}/recording_micro_allocator.cc
    ${TFM}/system_setup.cc
    ${TFM}/memory_planner/greedy_memory_planner.cc ${TFM}/memory_planner/linear_memory_planner.cc
    ${TFM}/kernels/internal/common.cc ${TFM}/kernels/internal/portable_tensor_utils.cc
    ${TFM}/kernels/internal/quantization_util.cc ${TFM}/kernels/internal/tensor_ctypes.cc)
  file(GLOB TFLM_ARENA ${TFM}/arena_allocator/*.cc)
  file(GLOB TFLM_KERNELS ${TFM}/kernels/*.cc)
  list(FILTER TFLM_ARENA EXCLUDE REGEX "_test\\.cc$")
  list(FILTER TFLM_KERNELS EXCLUDE REGEX "(_test|kernel_runner)\\.cc$")
  add_library(tflm STATIC ${TFLM_SRC} ${TFLM_ARENA} ${TFLM_KERNELS})
  target_include_directories(tflm PUBLIC ${TFLM_DIR} ${TFLM_DIR}/third_party/flatbuffers/include
                                         ${TFLM_DIR}/third_party/kissfft)
  target_compile_definitions(tflm PUBLIC TF_LITE_STATIC_MEMORY TF_LITE_DISABLE_X86_NEON
                                         FLATBUFFERS_LOCALE_INDEPENDENT=0)
  target_compile_options(tflm PRIVATE -O2 -w -fno-rtti -fno-exceptions)
  set_target_properties(tflm PROPERTIES CXX_STANDARD 17)

  file(GLOB MSF_SRC ${MSF_DIR}/src/*.c)
  add_library(msf STATIC ${MSF_SRC})
  target_include_directories(msf PUBLIC ${MSF_DIR}/include PRIVATE ${MSF_DIR}/src)
  target_compile_options(msf PRIVATE -O2 -w)

  set(MWW_FW ${CMAKE_CURRENT_SOURCE_DIR}/../firmware/main/audio/wake_words)
  add_executable(mww_sim mww/mww_sim.cc ${MWW_FW}/micro_wake_word.cc)
  target_include_directories(mww_sim PRIVATE ${MWW_FW} ${CMAKE_CURRENT_SOURCE_DIR}/mww/stub)
  target_compile_options(mww_sim PRIVATE -O2 -fno-rtti -fno-exceptions)
  set_target_properties(mww_sim PROPERTIES CXX_STANDARD 17)
  target_link_libraries(mww_sim tflm msf)
  if(EMSCRIPTEN)
    set_target_properties(mww_sim PROPERTIES OUTPUT_NAME mww)
    target_link_options(mww_sim PRIVATE
      -sMODULARIZE=1 -sEXPORT_NAME=CaccaWake -sENVIRONMENT=web
      -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=4MB
      "-sEXPORTED_RUNTIME_METHODS=['HEAPU8','HEAP16']" -O2)
    add_custom_command(TARGET mww_sim POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE_DIR:mww_sim>/mww.js $<TARGET_FILE_DIR:mww_sim>/mww.wasm
              ${CMAKE_CURRENT_SOURCE_DIR}/../firmware/main/audio/wake_words/micro/ciao_caccagotchi.tflite
              ${CMAKE_CURRENT_SOURCE_DIR}/web/)
  else()
    target_link_libraries(mww_sim m)
  endif()
endif()
