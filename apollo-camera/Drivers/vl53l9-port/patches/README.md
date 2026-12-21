# 这份补丁是什么

`stm32n6xx_hal_dcmipp.CCFR.patch` 是同事那份 VL53L9 工程里对
`Drivers/STM32N6xx_HAL_Driver/Src/stm32n6xx_hal_dcmipp.c` 的**未提交本地改动**，
2026-10-26 用 `git -C .../Apollo_vl53l9_inFSBL diff` 提取出来存档在这里。

改动只有两处，都在 `HAL_DCMIPP_CSI_SetConfig()` 里，把写入 CSI_PFCR 的 CCFR
字段从 `0x0CU` 改成 `0x20U`（D-PHY 时钟频率范围）。改动动机、生效条件、
是否必需，原始工程里没有任何记录，因此**不能推断为已验证结论**。

## 为什么要单独存档

`stm32n6xx_hal_dcmipp.c` 属于 CubeMX 管辖的厂商文件。base 现在的 HAL Src
只有 13 个、不含 dcmipp（实测 `ls Drivers/STM32N6xx_HAL_Driver/Src`），
所以在 .ioc 上加 DCMIPP 并重新生成时，CubeMX 会从固件包写入**未打补丁的**
原版文件。那份工程里能采到帧的这个改动就会无声消失，表现是 CSI 抓不到帧、
只报 DCMIPP 错误——很难查回是这里。

## 重新生成之后怎么处理（尚未决定）

1. 先用原版 HAL 上板测一次，记录 `tof_get_dcmipp_error()` 和是否出帧。
2. 出不了帧，再 `git apply` 这份补丁，并把结论写回本文件。
3. 更彻底的做法是把这两笔寄存器写入挪到 `vl53l9-port` 里（在
   `HAL_DCMIPP_CSI_SetConfig` 返回后补写 PFCR），让厂商树保持原样、重生成
   不再有风险。此路未验证过写入时机是否安全，**不要在没有板上数据前就写**。

补丁内容：`stm32n6xx_hal_dcmipp.CCFR.patch`
