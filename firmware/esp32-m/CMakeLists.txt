# AquaSensys Monitor Board (ESP32-WROOM-32E, 4 MB)
#   idf.py build        with ESP-IDF v6.1
# The C3 firmware goes inside this one (see main/CMakeLists.txt): build
# ../stm32-c3 first, or the result can't update a C3.
cmake_minimum_required(VERSION 3.22)
set(PROJECT_VER "4.0.0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(aquasensys-m)
