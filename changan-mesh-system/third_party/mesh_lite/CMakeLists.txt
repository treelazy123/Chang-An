set(srcs "src/esp_mesh_lite_espnow.c")
set(require_components "cjson" "esp_wifi" "app_update" "nvs_flash" "protobuf-c" "console" "iot_bridge" "cmake_utilities")

if (CONFIG_MESH_LITE_ENABLE)
    list(APPEND srcs "src/esp_mesh_lite.c" "src/esp_mesh_lite_port.c" "src/esp_mesh_lite_idf61.c" "src/esp_mesh_lite_log.c" "src/mesh_lite.pb-c.c")
endif()

if (CONFIG_MESH_LITE_PROV_ENABLE)
    message(FATAL_ERROR "Legacy provisioning is not ported to IDF 6.1. Use the no-router lab profiles.")
    list(APPEND srcs "src/wifi_prov/wifi_prov_mgr.c" "src/wifi_prov/zero_provisioning.c")
endif()

if (CONFIG_MESH_LITE_WIRELESS_DEBUG)
    list(APPEND srcs "src/esp_mesh_lite_wireless_debug.c")
endif()

idf_component_register(SRCS "${srcs}"
                       INCLUDE_DIRS include
                       REQUIRES ${require_components})

string(CONCAT LIBS "esp_mesh_lite_" "${IDF_TARGET}")

if(IDF_TARGET STREQUAL "esp32s31")
    # Public mesh_lite ships no S31 archive. The C61 core is the same closed
    # RISC-V implementation and calls only generic ESP-IDF APIs, so relabel its
    # float ABI for the S31 ilp32f toolchain. Replace with the official library
    # once Espressif publishes it.
    set(LIBS esp_mesh_lite_esp32s31)
    set(_mesh_lite_source ${CMAKE_CURRENT_SOURCE_DIR}/lib/libesp_mesh_lite_esp32c61.a)
    set(_mesh_lite_s31 ${CMAKE_BINARY_DIR}/mesh_lite/libesp_mesh_lite_esp32s31.a)
    set(_mesh_lite_patch ${MESH_SYSTEM_ROOT}/tools/patch_mesh_lite_lib.py)
    if(NOT EXISTS "${_mesh_lite_s31}" OR "${_mesh_lite_source}" IS_NEWER_THAN "${_mesh_lite_s31}"
       OR "${_mesh_lite_patch}" IS_NEWER_THAN "${_mesh_lite_s31}")
        idf_build_get_property(_mesh_lite_python PYTHON)
        execute_process(
            COMMAND "${_mesh_lite_python}" "${_mesh_lite_patch}"
                    --archive "${_mesh_lite_source}" --output "${_mesh_lite_s31}"
                    --ar "${CMAKE_AR}" --objcopy "${CMAKE_OBJCOPY}"
            RESULT_VARIABLE _mesh_lite_result)
        if(NOT _mesh_lite_result EQUAL 0)
            message(FATAL_ERROR "Could not prepare the ESP32-S31 Mesh-Lite core library.")
        endif()
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_mesh_lite_source}" "${_mesh_lite_patch}")
    set(_mesh_lite_archive ${_mesh_lite_s31})
else()
    set(_mesh_lite_archive ${CMAKE_CURRENT_SOURCE_DIR}/lib/lib${LIBS}.a)
endif()

add_library(${LIBS} STATIC IMPORTED)
set_property(TARGET ${LIBS} PROPERTY IMPORTED_LOCATION ${_mesh_lite_archive})
target_link_libraries(${COMPONENT_LIB} INTERFACE ${LIBS})
set_property(TARGET ${LIBS} APPEND PROPERTY INTERFACE_LINK_LIBRARIES ${COMPONENT_LIB})

include(package_manager)
if (CONFIG_MESH_LITE_ENABLE)
    cu_pkg_define_version(${CMAKE_CURRENT_LIST_DIR})
endif()
