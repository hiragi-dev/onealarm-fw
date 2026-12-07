# ファームウェアのロジックのテスト。Macでビルドして実行する
#   cmake -S test -B test/build && cmake --build test/build -j && ./test/build/alarm_core_test
cmake_minimum_required(VERSION 3.16)
project(onealarm_test CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 実機ビルドで使用するArduinoのArduinoJsonをそのまま使用し、バージョンの不一致を防ぐ。
# 存在しなければGitHubから取得する。
set(ARDUINOJSON_DIR "$ENV{HOME}/Documents/Arduino/libraries/ArduinoJson" CACHE PATH "ArduinoJson source")
if(EXISTS "${ARDUINOJSON_DIR}/src/ArduinoJson.h")
  message(STATUS "ArduinoJson: ${ARDUINOJSON_DIR}")
  set(ARDUINOJSON_INC "${ARDUINOJSON_DIR}/src")
else()
  message(STATUS "ArduinoJson: fetching v7.4.3")
  include(FetchContent)
  FetchContent_Declare(arduinojson
    URL https://github.com/bblanchon/ArduinoJson/archive/refs/tags/v7.4.3.tar.gz)
  FetchContent_MakeAvailable(arduinojson)
  set(ARDUINOJSON_INC "${arduinojson_SOURCE_DIR}/src")
endif()

# ロジックは実機と同じファイルを使用する
add_executable(alarm_core_test
  main.cpp
  alarm_core_test.cpp
  ../main/src/core/alarm_core.cpp)
target_include_directories(alarm_core_test PRIVATE
  ../main/src/core
  "${ARDUINOJSON_INC}")
target_compile_options(alarm_core_test PRIVATE -Wall -Wextra)

# onealarm-appの共通テストケースを実機のロジックで実行する。testing.mdの層2。
# ケースのファイルは実行時に読み込むため、onealarm-appを更新してもビルドし直す必要はない
set(CONTRACT_JSON "${CMAKE_CURRENT_SOURCE_DIR}/../../onealarm-app/contract/edge-contract.json"
  CACHE FILEPATH "onealarm-appのcontract/edge-contract.json")
add_executable(contract_test
  contract_test.cpp
  ../main/src/core/alarm_core.cpp)
target_include_directories(contract_test PRIVATE
  ../main/src/core
  "${ARDUINOJSON_INC}")
target_compile_definitions(contract_test PRIVATE CONTRACT_JSON="${CONTRACT_JSON}")
target_compile_options(contract_test PRIVATE -Wall -Wextra)
