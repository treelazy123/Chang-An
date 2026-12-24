idf_component_register(SRCS "main.c" "failover.c" PRIV_REQUIRES
    bt esp_event esp_http_server esp_netif esp_timer esp_wifi nvs_flash esp_hw_support)
