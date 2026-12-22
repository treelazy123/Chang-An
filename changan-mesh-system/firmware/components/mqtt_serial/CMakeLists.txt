# REQUIRES must stay static: IDF 6.1 resolves the component graph before
# sdkconfig is loaded, so a role-gated entry is silently dropped and its include
# path never reaches the compiler. Role gating happens in the sources and in
# image_upload/CMakeLists.txt instead.
set(req app_protocol parent_policy parent_auth service_discovery node_role esp_netif esp_timer lwip freertos log mqtt mbedtls nvs_flash task_agent tunnel_io image_upload apollo_link)
if(NOT IDF_TARGET STREQUAL "esp32s31")
    list(APPEND req esp_driver_usb_serial_jtag)
endif()
set(embedded)
if(CONFIG_APP_TRANSPORT_MQTT_SERIAL AND NOT CONFIG_APP_ROLE_UGV_ROOT)
    set(mqtt_identity_dir "${MESH_SYSTEM_ROOT}/secrets/${CONFIG_APP_NODE_ID}")
    if(MESH_TLS_TEST_IDENTITY_DIR)
        if(NOT CONFIG_APP_ROLE_UAV)
            message(FATAL_ERROR "Untrusted-client TLS test is restricted to the UAV role")
        endif()
        set(mqtt_identity_dir "${MESH_TLS_TEST_IDENTITY_DIR}")
        message(WARNING "NEGATIVE TLS TEST: embedding untrusted client certificate; Broker must reject this identity")
    endif()
    foreach(file ca.pem client.pem client.key)
        if(NOT EXISTS "${mqtt_identity_dir}/${file}")
            message(FATAL_ERROR "Missing MQTT identity: run tools/provision_mqtt.py before building MQTT profiles")
        endif()
        list(APPEND embedded "${mqtt_identity_dir}/${file}")
    endforeach()
endif()
set(sources "mqtt_serial.c" "cap_measure.c")
if(CONFIG_APP_TRANSPORT_MQTT_SERIAL AND CONFIG_APP_ROLE_UGV_ROOT)
    list(APPEND sources "../../apps/ugv_root/serial_tunnel.c")
endif()
idf_component_register(SRCS ${sources} INCLUDE_DIRS "include"
    REQUIRES ${req} EMBED_TXTFILES ${embedded})
if(NOT IDF_TARGET STREQUAL "esp32s31" AND
   CONFIG_APP_TRANSPORT_MQTT_SERIAL AND CONFIG_APP_ROLE_UGV_ROOT AND
   (CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG OR CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG))
    message(FATAL_ERROR "UGV MQTT tunnel reserves native USB; choose UART0 and secondary None")
endif()
