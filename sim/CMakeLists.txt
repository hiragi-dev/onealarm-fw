# OneAlarm UI シミュレーター (Mac / SDL2)
#   cmake -S sim -B sim/build && cmake --build sim/build -j
#   ./sim/build/onealarm_sim
cmake_minimum_required(VERSION 3.16)
project(onealarm_sim C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(SDL2 REQUIRED)

set(LV_CONF_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../lv_conf.h" CACHE STRING "" FORCE)
set(LV_CONF_BUILD_DISABLE_EXAMPLES ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_DEMOS ON CACHE BOOL "" FORCE)
set(LV_CONF_BUILD_DISABLE_THORVG_INTERNAL ON CACHE BOOL "" FORCE)

# 実機ビルドが使う Arduino の LVGL (lvgl@9.2.2) をそのまま使い、版ずれを防ぐ。
# 無ければ同じ版を GitHub から取ってくる。
set(LVGL_DIR "$ENV{HOME}/Documents/Arduino/libraries/lvgl" CACHE PATH "LVGL source")
if(EXISTS "${LVGL_DIR}/CMakeLists.txt")
  message(STATUS "LVGL: ${LVGL_DIR}")
  add_subdirectory("${LVGL_DIR}" "${CMAKE_BINARY_DIR}/lvgl")
else()
  message(STATUS "LVGL: fetching v9.2.2")
  include(FetchContent)
  FetchContent_Declare(lvgl
    URL https://github.com/lvgl/lvgl/archive/refs/tags/v9.2.2.tar.gz)
  FetchContent_MakeAvailable(lvgl)
endif()

# lv_conf.h の中で SDL ドライバを有効にする目印
target_compile_definitions(lvgl PUBLIC ONEALARM_SIM=1)
# <SDL2/SDL.h> で読めるように SDL2 の一つ上のディレクトリも足す
get_target_property(_sdl_inc SDL2::SDL2 INTERFACE_INCLUDE_DIRECTORIES)
foreach(_d ${_sdl_inc})
  get_filename_component(_parent "${_d}" DIRECTORY)
  target_include_directories(lvgl PUBLIC "${_d}" "${_parent}")
endforeach()
target_link_libraries(lvgl PUBLIC SDL2::SDL2)

# 画面のコードは実機とまったく同じファイルを使う
add_executable(onealarm_sim
  main.c
  ../main/src/ui/ui.c)
target_include_directories(onealarm_sim PRIVATE ../main/src/ui)
target_link_libraries(onealarm_sim PRIVATE lvgl)
