#include "usb_frame.h"
#include <string.h>
#include "esp_rom_crc.h"

// S17U | uint16 payload length | uint32 CRC32(payload) | UDP payload (network order).
// Rescan inside failed frames so one missing USB chunk cannot lose framing indefinitely.
void usb_feed(usb_parser_t *parser, const uint8_t *data, size_t size, ts_send_fn emit)
{
    uint8_t *p = parser->bytes;
    while (size) {
        size_t take = sizeof(parser->bytes) - parser->used;
        if (take > size) {
            take = size;
        }
        memcpy(p + parser->used, data, take);
        parser->used += take;
        data += take;
        size -= take;

        size_t pos = 0;
        while (parser->used - pos >= 10) {
            const uint8_t *header = p + pos;
            size_t len = ((size_t)header[4] << 8) | header[5];
            if (memcmp(header, "S17U", 4) != 0 || len < 4 || len > UDP_PAYLOAD) {
                ++pos;
                ++parser->discarded;
                continue;
            }
            if (parser->used - pos < len + 10) {
                break;
            }
            uint32_t crc = (uint32_t)header[6] << 24 | (uint32_t)header[7] << 16 |
                           (uint32_t)header[8] << 8 | header[9];
            if (esp_rom_crc32_le(0, header + 10, len) != crc) {
                ++pos;
                ++parser->discarded;
                continue;
            }
            ts_datagram_t packet = {.size = len};
            memcpy(packet.data, header + 10, len);
            emit(&packet);
            pos += 10 + len;
        }
        if (pos) {
            parser->used -= pos;
            memmove(p, p + pos, parser->used);
        }
    }
}
