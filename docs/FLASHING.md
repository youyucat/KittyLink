# 烧录

发布固件是包含 bootloader、分区表和应用的合并镜像，烧录到地址 `0x0`。

```powershell
python -m esptool --chip esp32s3 -b 460800 `
  --before default_reset --after hard_reset write_flash `
  0x0 firmware\bin\kittylink-horco-s3-radio.bin
```

进入下载模式时按住 K-A / GPIO0 上电，或按 Horco 板的既有下载流程操作。进入下载模式
与业务配对无关，业务配对使用 K-B / GPIO21。

## Radio 模式

发送端和接收端都烧写 `kittylink-horco-s3-radio.bin`。

发送端：

- 用 USB 连接电脑 A。
- 由 `kittylink-gateway` 独占打开 USB 接口。
- 配对由电脑 A 的 KittyLink/EmberProbe 发起。

接收端：

- 连接目标板供电或使用独立电源。
- 无需连接电脑 USB。
- 未配置时短按 K-B 一次并松手。

## Wi-Fi 备用模式

`kittylink-horco-s3-wifi.bin` 是互斥的单机 Wi-Fi 备用镜像。烧写后 RadioLink 多槽网关不可用，
直到重新烧回 Radio 镜像。Wi-Fi 参数仍可通过 DAP 厂商命令 `0x86` 或既有控制口配置。

## 校验

`SHA256SUMS` 同时覆盖合并固件和 Windows 网关程序。烧录前可在仓库根目录校验：

```powershell
Get-FileHash firmware\bin\*.bin,host\bin\kittylink-gateway.exe -Algorithm SHA256
```
