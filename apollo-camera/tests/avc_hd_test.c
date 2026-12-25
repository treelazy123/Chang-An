/* Host only: cc -O2 tests/avc_hd_test.c -o /tmp/avc_hd_test && /tmp/avc_hd_test */
#include "../Components/spi_link/Inc/avc_hd.h"
#include <assert.h>

static uint8_t image[704][832];

int main(void)
{
    for (unsigned y = 0; y < 704; ++y)
        for (unsigned x = 0; x < 832; ++x)
            image[y][x] = (x + y) & 255;
    avc_hd_luma(image);
    avc_hd_luma(image + 352);
    for (unsigned y = 0; y < 704; ++y) {
        for (unsigned x = 0; x < 832; ++x) {
            unsigned gray = (x + y) & 255;
            unsigned expected = x < 804 ? 16 + (gray*219+127)/255 : gray;
            assert(image[y][x] == expected);
        }
    }
    return 0;
}
