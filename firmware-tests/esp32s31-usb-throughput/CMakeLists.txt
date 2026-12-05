cmake_minimum_required(VERSION 3.22)

set(IDF_TARGET esp32s31 CACHE STRING "USB throughput test target")
set(COMPONENTS main)
set(ENV{IDF_COMPONENT_MANAGER} "0")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../changan-mesh-system/third_party/cherryusb")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(s31_usb_throughput)

if(NOT IDF_TARGET STREQUAL "esp32s31")
    message(FATAL_ERROR "This firmware requires ESP32-S31.")
endif()
