# AquaSensys Control Boards C1 and C3 (STM32G031K8T6): one image for both
#   cmake --preset release && cmake --build --preset release
# Opens in STM32CubeIDE, or VS Code with the STM32Cube extension, as a CMake
# project. The ST drivers (low-layer, header only) come from ST's own
# repositories, pinned to the commits below.
cmake_minimum_required(VERSION 3.22)
project(aquasensys-c LANGUAGES C ASM)

include(FetchContent)
# SOURCE_SUBDIR points nowhere on purpose: only the sources are wanted, not any
# build files they carry
FetchContent_Declare(cmsis_core GIT_REPOSITORY https://github.com/STMicroelectronics/cmsis_core.git
                     GIT_TAG 1f0cb46299afcb71934d25ce1763915d407c2a5b SOURCE_SUBDIR sources-only)
FetchContent_Declare(cmsis_device GIT_REPOSITORY https://github.com/STMicroelectronics/cmsis_device_g0.git
                     GIT_TAG 7c77b7cbcee497dfbb5cc08f9562a80515e78013 SOURCE_SUBDIR sources-only)
FetchContent_Declare(hal_driver GIT_REPOSITORY https://github.com/STMicroelectronics/stm32g0xx_hal_driver.git
                     GIT_TAG 289ef6c8ff0922878e99d253f29be76851f8f28e SOURCE_SUBDIR sources-only)
set(FETCHCONTENT_QUIET OFF)
FetchContent_MakeAvailable(cmsis_core cmsis_device hal_driver)

add_executable(aquasensys-c
  Core/Src/main.c
  Core/Src/app.c
  Core/Src/board.c
  Core/Src/power_meas.c
  Core/Src/firing.c
  Core/Src/soft_starter.c
  Core/Src/link_slave.c
  ../shared/aqs_link.c
  ${cmsis_device_SOURCE_DIR}/Source/Templates/system_stm32g0xx.c
  ${cmsis_device_SOURCE_DIR}/Source/Templates/gcc/startup_stm32g031xx.s)

target_include_directories(aquasensys-c PRIVATE Core/Inc ../shared)
target_include_directories(aquasensys-c SYSTEM PRIVATE
  ${cmsis_core_SOURCE_DIR}/CMSIS/Core/Include
  ${cmsis_device_SOURCE_DIR}/Include
  ${hal_driver_SOURCE_DIR}/Inc)
target_compile_definitions(aquasensys-c PRIVATE STM32G031xx)
set(CPU -mcpu=cortex-m0plus -mthumb)
target_compile_options(aquasensys-c PRIVATE ${CPU} -ffunction-sections -fdata-sections
  $<$<COMPILE_LANGUAGE:C>:-std=gnu11 -O2 -Wall -Wextra -Wshadow -Werror>)
# ST's file, not ours to fix
set_source_files_properties(${cmsis_device_SOURCE_DIR}/Source/Templates/system_stm32g0xx.c
  PROPERTIES COMPILE_OPTIONS "-Wno-error")
target_link_options(aquasensys-c PRIVATE ${CPU} -T${CMAKE_SOURCE_DIR}/STM32G031K8Tx.ld
  --specs=nano.specs --specs=nosys.specs -Wl,--gc-sections -Wl,-Map=aquasensys-c.map -Wl,--print-memory-usage)

add_custom_command(TARGET aquasensys-c POST_BUILD
  COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:aquasensys-c> aquasensys-c.bin
  COMMAND ${CMAKE_SIZE} $<TARGET_FILE:aquasensys-c>)
