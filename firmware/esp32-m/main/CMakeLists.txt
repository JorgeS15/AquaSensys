# The C3 image to embed: -DC3_BIN=<file>, or the one built in ../stm32-c3.
# Without it a placeholder goes in and the C3 updater stays off.
set(c3_embedded "${CMAKE_CURRENT_BINARY_DIR}/c3_firmware.bin")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  if(NOT C3_BIN)
    set(C3_BIN "${CMAKE_CURRENT_LIST_DIR}/../../stm32-c3/build/aquasensys-c3.bin")
  endif()
  if(EXISTS "${C3_BIN}")
    configure_file("${C3_BIN}" "${c3_embedded}" COPYONLY)
  else()
    message(WARNING "No C3 firmware at ${C3_BIN}: this build can't update a C3")
    file(WRITE "${c3_embedded}" "none")
  endif()
endif()

idf_component_register(
  SRCS main.cpp config.cpp storage.cpp sensors.cpp control.cpp c3_updater.cpp net.cpp
       web.cpp status_json.cpp zip.cpp mqtt.cpp updates.cpp
  INCLUDE_DIRS .
  EMBED_TXTFILES selftest.html
  EMBED_FILES "${c3_embedded}"
  REQUIRES pump_logic esp_driver_gpio esp_driver_uart esp_driver_spi esp_driver_pcnt esp_driver_sdspi
           sdmmc fatfs vfs nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_http_client
           esp-tls mbedtls app_update esp_app_format esp_timer esp_rom esp_system bootloader_support spi_flash)

# The CI run number names the release a build belongs to; 0 in a local build
if(NOT AQS_BUILD_NUMBER)
  set(AQS_BUILD_NUMBER 0)
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE AQS_BUILD_NUMBER=${AQS_BUILD_NUMBER})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
