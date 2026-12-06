# CaccaGotchi simulator: the pet UI compiled to WebAssembly.
#
#   emcmake cmake -B build -DLVGL_DIR=/path/to/lvgl   (LVGL v9.5.0)
#   cmake --build build
#
# Output: build/caccagotchi.js + caccagotchi.wasm, copied next to web/.
cmake_minimum_required(VERSION 3.16)
project(caccagotchi_sim C)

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
