# PC上で動く疑似ファームウェア。testing.mdの層3で、onealarm-appのe2eテストが使う
#   cmake -S host -B host/build && cmake --build host/build -j
# libmosquittoが必要。Macは brew install mosquitto、Ubuntuは apt install libmosquitto-dev
cmake_minimum_required(VERSION 3.16)
project(onealarm_edge_host CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ArduinoJsonの取得はtest/CMakeLists.txtと同じ。実機ビルドと同じ版を使う
set(ARDUINOJSON_DIR "$ENV{HOME}/Documents/Arduino/libraries/ArduinoJson" CACHE PATH "ArduinoJson source")
if(EXISTS "${ARDUINOJSON_DIR}/src/ArduinoJson.h")
  set(ARDUINOJSON_INC "${ARDUINOJSON_DIR}/src")
else()
  include(FetchContent)
  FetchContent_Declare(arduinojson
    URL https://github.com/bblanchon/ArduinoJson/archive/refs/tags/v7.4.3.tar.gz)
  FetchContent_MakeAvailable(arduinojson)
  set(ARDUINOJSON_INC "${arduinojson_SOURCE_DIR}/src")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(MOSQUITTO REQUIRED IMPORTED_TARGET libmosquitto)

# ロジックは実機と同じファイルを使う
add_executable(edge_host
  edge_host.cpp
  ../main/src/core/alarm_core.cpp)
target_include_directories(edge_host PRIVATE
  ../main/src/core
  "${ARDUINOJSON_INC}")
target_link_libraries(edge_host PRIVATE PkgConfig::MOSQUITTO)
target_compile_options(edge_host PRIVATE -Wall -Wextra)
