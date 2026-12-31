# Standalone host build of the ProFlame 2 tests. No ESPHome dependency, no
# toolchain — runs anywhere with a C++17 compiler. test_safety runs the rest of
# the component against the stand-ins in esphome_stub.h. Build:
#
#     cd components/proflame2/test
#     cmake -B build
#     cmake --build build
#     ctest --test-dir build --output-on-failure

cmake_minimum_required(VERSION 3.16)
project(proflame2_decode_test CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

add_executable(test_decode
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_decode.cpp
  ${CMAKE_CURRENT_LIST_DIR}/test_decode.cpp
)
target_include_directories(test_decode PRIVATE ${CMAKE_CURRENT_LIST_DIR}/..)
target_compile_options(test_decode PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)

foreach(header
    core/application.h core/component.h core/defines.h core/gpio.h core/hal.h
    core/helpers.h core/log.h core/preferences.h
    components/api/api_server.h components/binary_sensor/binary_sensor.h
    components/button/button.h
    components/climate/climate.h components/light/light_output.h
    components/light/light_state.h components/number/number.h
    components/sensor/sensor.h components/spi/spi.h
    components/switch/switch.h components/text_sensor/text_sensor.h)
  file(WRITE ${CMAKE_BINARY_DIR}/stubs/esphome/${header}
    "#pragma once\n#include \"esphome_stub.h\"\n")
endforeach()

add_executable(test_safety
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_cc1101.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_climate.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_decode.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_learn.cpp
  ${CMAKE_CURRENT_LIST_DIR}/../proflame2_rx.cpp
  ${CMAKE_CURRENT_LIST_DIR}/test_safety.cpp
)
target_include_directories(test_safety PRIVATE
  ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_LIST_DIR}/.. ${CMAKE_BINARY_DIR}/stubs)

enable_testing()
add_test(NAME decoder COMMAND test_decode)
add_test(NAME safety COMMAND test_safety)
