# STM32N657 VENC dependencies

This directory contains the H.264 subset of ST's STM32CubeN6 example dependencies. Sources are local so a clean build does not need network access.

* `inc/`, `source/` and `LICENSE.md` come from [STM32CubeN6 VideoEncoder](https://github.com/STMicroelectronics/STM32CubeN6/tree/eefc74e561090d0d528efcad7225685e387b6dd6/Middlewares/Third_Party/VideoEncoder). The Hantro sources carry their own BSD-3-Clause notices.
* `port/ewl_conf.h` comes from the [bare-metal example](https://github.com/STMicroelectronics/STM32CubeN6/blob/eefc74e561090d0d528efcad7225685e387b6dd6/Projects/STM32N6570-DK/Applications/VENC/VENC_SDCard/Appli/Inc/ewl_conf.h).
* `port/ewl_impl.*` and `port/LICENSE.md` come from [ST's EWL wrapper](https://github.com/STMicroelectronics/stm32-mw-venc-ewl/tree/f161854474046e34dcd7aa8f07fe71e8ea332cef).
* `port/stm32n6xx_ll_venc.*` comes from [STM32N6 HAL](https://github.com/STMicroelectronics/stm32n6xx-hal-driver/tree/d88071ed0adc1991a5daed6f20ab311f80bb33b7). See the STM32 HAL license in `../../Drivers/STM32N6xx_HAL_Driver/`.

The Appli build includes these sources through `Components/spi_link/h264.mk` when the flash script selects `VD55G1 --video --h264`. The Apollo integration overrides the weak EWL linear allocator to use a dedicated non-cacheable buffer. The CPU-only control structures use newlib allocation. The driver polls VENC with a timeout.
