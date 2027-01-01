# #461 host harness: the real nvs_guard + the vendored nvs_flash on the IDF
# Linux target (esp_partition flash emulator). See README.md.
cmake_minimum_required(VERSION 3.22)

# The vendored copy (components/nvs_flash) must override IDF's, exactly as in
# the firmware build; main/CMakeLists.txt fails the build if it doesn't.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components/nvs_flash")
set(COMPONENTS main)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(nvs_host)
