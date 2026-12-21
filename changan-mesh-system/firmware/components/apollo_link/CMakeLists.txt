# SPI slave receiver for the Apollo STM32N6 depth frames. Only the L4 micro_uav
# leaf carries the camera link and the image upload queue; other roles compile
# just the include path so the header stays includable without pulling in the
# SPI receiver source.
# REQUIRES must stay static: IDF 6.1 resolves the component graph before
# sdkconfig is loaded, so a role-gated entry is silently dropped and its include
# path never reaches the compiler. Only SRCS is role-gated here.
if(CONFIG_APP_ROLE_MICRO_UAV)
    idf_component_register(SRCS "apollo_link.c" "apollo_power.c" INCLUDE_DIRS "include"
        REQUIRES freertos log heap esp_timer esp_driver_spi esp_driver_gpio esp_driver_i2c esp_driver_usb_serial_jtag)
else()
    idf_component_register(INCLUDE_DIRS "include"
        REQUIRES freertos log heap esp_timer esp_driver_spi esp_driver_gpio esp_driver_i2c esp_driver_usb_serial_jtag)
endif()
