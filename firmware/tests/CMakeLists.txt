# Runs the real C3 firmware (all but the register access) and the real pump
# logic of the ESP32 on a PC, against a simulated three-phase motor.
#   cmake -S . -B build && cmake --build build && ctest --test-dir build -j4 --output-on-failure
cmake_minimum_required(VERSION 3.22)
project(aquasensys-tests LANGUAGES C CXX)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-Wall -Wextra -fsanitize=undefined,address -fno-sanitize-recover=all)
add_link_options(-fsanitize=undefined,address)

set(C3 ../stm32-c3/Core)
set(LOGIC ../esp32-m/components/pump_logic)
add_executable(tests test_main.cpp plant.cpp
  ${C3}/Src/app.c ${C3}/Src/power_meas.c ${C3}/Src/firing.c ${C3}/Src/soft_starter.c ${C3}/Src/link_slave.c
  ../shared/aqs_link.c
  ${LOGIC}/src/c3_link.cpp ${LOGIC}/src/pump_controller.cpp ${LOGIC}/src/pump_system.cpp)
target_include_directories(tests PRIVATE ${C3}/Inc ../shared ${LOGIC}/include)
enable_testing()
foreach(part RANGE 1 8)     # in parts, for ctest -j
  add_test(NAME firmware-${part} COMMAND tests ${part}/8)
endforeach()

include(FetchContent)
FetchContent_Declare(arduinojson GIT_REPOSITORY https://github.com/bblanchon/ArduinoJson.git
                     GIT_TAG v7.4.2 SOURCE_SUBDIR sources-only)
FetchContent_MakeAvailable(arduinojson)
add_executable(test_config test_config.cpp ../esp32-m/main/config.cpp ../shared/aqs_link.c)
target_include_directories(test_config PRIVATE ../esp32-m/main ../shared)
target_include_directories(test_config SYSTEM PRIVATE ${arduinojson_SOURCE_DIR}/src)
add_test(NAME config COMMAND test_config ${CMAKE_CURRENT_SOURCE_DIR}/../../code/sd/config.json)
