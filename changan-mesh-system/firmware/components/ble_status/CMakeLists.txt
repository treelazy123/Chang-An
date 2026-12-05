set(sources)
if(CONFIG_APP_BLE_STATUS)
    list(APPEND sources "ble_status.c")
endif()
idf_component_register(SRCS ${sources} INCLUDE_DIRS "include"
    PRIV_REQUIRES bt app_protocol node_role freertos)
