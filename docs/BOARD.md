# Horco DAP_HS 硬件映射

以下映射以 `DAP_HS_ESP_20231027_analysis` 源码、原理图
`SCH_SCH_V0_1_1-P1_2026-12-29.png` 和网表
`Netlist_SCH_V0_1_1-P1_2026-12-29.tel` 为准。

| 功能 | ESP32-S3 GPIO | 说明 |
| --- | ---: | --- |
| K-A / BOOT | 0 | 保留为下载模式按键 |
| K-B / 配对、清除、切槽 | 21 | 接收端短按配对；已配置 3 秒重配，6 秒清除 |
| UART1 TX | 42 | 目标串口 |
| UART1 RX | 41 | 目标串口 |
| SWCLK / TCK | 37 | 独立输出 |
| SWDIO / TMS 主机输出 | 47 | 经 R15 100 Ω 接目标 DIO |
| SWDIO 主机输入回读 | 35 | 仅输入 |
| SWDIO 方向控制 | 36 | 低：接通 GPIO47；高：接通 GPIO35 |
| 目标 nRESET | 40 | 低有效 |
| TDI | 39 | 当前 Horco 配置不启用 JTAG |
| TDO | 38 | 当前 Horco 配置不启用 JTAG |
| WS2812 | 48 | 单灯状态 |
| USB D- / D+ | 19 / 20 | ESP32-S3 原生 USB OTG |

原理图确认 SGM3157 的 B0 接 GPIO47，B1 接 GPIO35，Select 接 GPIO36；R7 为 NC。
GPIO35 不可配置为输出，GPIO47 不承担回读。方向切换时必须保持 SWCLK 电平，不能制造
额外时钟沿。

## 角色与镜像

发送端和接收端使用同一份 RadioLink 镜像。连接电脑 A 并由网关打开 USB 接口的板作为
发送端；无 USB 主机且已配置为接收端的板服务目标板。

RadioLink 与探针 Wi-Fi STA 共用同一射频硬件，因此作为互斥备用模式分别编译：

- `firmware/bin/kittylink-horco-s3-radio.bin`：多主机网关、多槽 RadioLink。
- `firmware/bin/kittylink-horco-s3-wifi.bin`：单机 Wi-Fi 备用镜像，不与 RadioLink 同时运行。

切换备用模式时重新烧写对应镜像；不要在设备运行期间同时启用两套 2.4 GHz 协议。
