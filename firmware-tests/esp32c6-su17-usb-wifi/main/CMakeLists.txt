idf_component_register(SRCS "main.c" "ts_stream.c" "usb_frame.c"
    PRIV_REQUIRES esp_driver_usb_serial_jtag esp_event esp_netif esp_wifi lwip nvs_flash)
