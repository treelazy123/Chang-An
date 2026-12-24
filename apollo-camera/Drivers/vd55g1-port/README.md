# Apollo VD55G1 适配层

源自本机 Apollo_base 的 Drivers/vd55g1-port。厂商核心和两个版本的 patch 位于 Drivers/vd55g1。

- board_sensor.h 根据 APOLLO_SENSOR 选择 L9 或 VD55G1。两个模式互斥，各自拥有 DCMIPP 帧回调。
- board_bus.h 和 board_csi.h 定义 I2C1 地址 0x20、PA1 复位、PF13 低电平选通、VC0 和 Pipe1。
- Components/spi_link/Src/camera.c 在 Appli 配置 PA8 上的 HSE/4 时钟、启动传感器、维护缓存并发送 804×704 灰度图。
- 当前工程没有引入 swvlog。失败阶段、返回码及 DCMIPP 和 CSI 状态通过格式 5 的诊断包送至 watch。
