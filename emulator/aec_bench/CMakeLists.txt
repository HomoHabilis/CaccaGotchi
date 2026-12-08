# CaccaGotchi: runs Espressif's real AEC (esp-sr, same version as the
# firmware) on recorded or simulated audio, in QEMU or on the board.
# See ../../tools/aec_sim/README.md.
cmake_minimum_required(VERSION 3.22)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aec_bench)
