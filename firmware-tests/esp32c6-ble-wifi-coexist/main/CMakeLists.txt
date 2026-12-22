idf_component_register(SRCS "main.c" PRIV_REQUIRES
    bt esp_event esp_hw_support esp_netif esp_timer esp_wifi lwip nvs_flash)
