if(IDF_TARGET STREQUAL "esp32s31")
    set(sources "tunnel_io_s31.c")
    set(requires cherryusb freertos log esp_system esp_timer)
else()
    set(sources "tunnel_io_c6.c")
    set(requires esp_driver_usb_serial_jtag freertos)
endif()

idf_component_register(SRCS ${sources} INCLUDE_DIRS "include" REQUIRES ${requires})
