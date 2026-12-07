# OneAlarmのUIシミュレーター。MacでSDL2を使用する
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

# 実機ビルドで使用するArduinoのlvgl@9.2.2をそのまま使用し、バージョンの不一致を防ぐ。
# 存在しなければ同じバージョンをGitHubから取得する。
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

# lv_conf.hでSDLドライバを有効にするための定義
target_compile_definitions(lvgl PUBLIC ONEALARM_SIM=1)
# <SDL2/SDL.h>で読み込めるよう、SDL2の1つ上のディレクトリもインクルードパスに追加する
get_target_property(_sdl_inc SDL2::SDL2 INTERFACE_INCLUDE_DIRECTORIES)
foreach(_d ${_sdl_inc})
  get_filename_component(_parent "${_d}" DIRECTORY)
  target_include_directories(lvgl PUBLIC "${_d}" "${_parent}")
endforeach()
target_link_libraries(lvgl PUBLIC SDL2::SDL2)

# 画面のコードは実機と同じファイルを使用する
add_executable(onealarm_sim
  main.c
  ../main/src/ui/ui.c)
target_include_directories(onealarm_sim PRIVATE ../main/src/ui)
target_link_libraries(onealarm_sim PRIVATE lvgl)
