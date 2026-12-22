idf_component_register(SRCS "main.c"
    PRIV_INCLUDE_DIRS "../.local"
    PRIV_REQUIRES esp_driver_usb_serial_jtag esp_wifi esp_netif esp_event esp_timer esp_rom nvs_flash lwip)
string(TOUPPER "${CONFIG_APP_AP_NODE_ID}" ap_id)
target_compile_definitions(${COMPONENT_LIB} PRIVATE APP_SSID="ChangAn-${ap_id}")
