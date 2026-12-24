idf_component_register(SRCS "main.c" "usb_link.c" PRIV_REQUIRES cherryusb esp_system esp_timer esp_wifi esp_netif esp_event nvs_flash freertos lwip log esp_rom)
