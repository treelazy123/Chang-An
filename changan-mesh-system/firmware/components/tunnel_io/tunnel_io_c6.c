/* ESP32-C6 root: native USB Serial/JTAG link to the host bridge. */
#include "sdkconfig.h"
#if !CONFIG_IDF_TARGET_ESP32S31

#include "driver/usb_serial_jtag.h"
#include "tunnel_io.h"

esp_err_t tunnel_io_install(void)
{
    usb_serial_jtag_driver_config_t config = {.rx_buffer_size = 4096, .tx_buffer_size = 4096};
    return usb_serial_jtag_driver_install(&config);
}

int tunnel_io_read(void *buffer, size_t size, TickType_t ticks)
{
    return usb_serial_jtag_read_bytes(buffer, size, ticks);
}

int tunnel_io_write(const void *buffer, size_t size, TickType_t ticks)
{
    return usb_serial_jtag_write_bytes(buffer, size, ticks);
}

bool tunnel_io_high_speed(void)
{
    return false;
}

#endif
