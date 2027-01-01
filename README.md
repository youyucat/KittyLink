# KittyLink

> 当前发布版本：`v0.3.0`

KittyLink 是一套基于 **Horco DAP_HS ESP32-S3** 的一主多从无线调试方案：

- 电脑 A 用 USB 连接一块**发送端**探针。
- 最多 8 块**接收端**探针通过 2.4 GHz 私有链路连接不同目标板。
- 电脑 B、C 通过局域网共享电脑 A 的发送端，各自占用一个接收端槽位。
- 不同电脑可以操作不同接收端；多名开发者也可以为同一接收端排队，当前使用者让出后自动交接。
- 同一接收端同一时间仍只允许一台电脑实际烧录或调试，避免两个操作互相破坏。
- 支持目标 MCU 烧录、OpenOCD 调试、RTT、变量采样、外设、RTOS 和目标 UART 实时读取。

> 重要：KittyLink 的多槽无线功能只存在于 `kittylink-horco-s3-radio.bin`。
> `kittylink-horco-s3-wifi.bin` 是互斥的单机 Wi-Fi 备用镜像，不能用于一主多从网关。

## 技术来源与组成

KittyLink 建立在 XR-DAP 开源生态的 CMSIS-DAP、SWD、RadioLink 等基础实现之上，并使用
`third_party/xrdap-core` 与 `host/xrdap` 作为上游依赖。上游代码保留原名称、许可证和来源说明。

在这些基础能力之上，KittyLink 实现了面向多主机共享探针的资源管理层：

- 一个 USB 发送端服务多台电脑和多个接收端槽位。
- 客户端认证、独占活动租约、FIFO 排队和自动交接。
- KLY1 TCP 网关协议、公平调度和局域网重连。
- 插件、KLY1 连接、网关 USB 和发送端 `0x87` Hub 端到端 4 深度 DAP 流水线。
- **v0.3.0 原生 `0x8A` KittyFlash 边缘极速烧录**：将 416 B STM32F407/F427（最高 2 MB 双 Bank）Flashloader 下沉至目标片内 SRAM，结合片上硬件 CRC32 扇区增量跳擦、Ping-Pong 双缓冲、自适应 LZ4 压缩与异步擦除轮询，实测无线烧录达到 STM32F4 Flash 物理编程极限。
- 本机 `127.0.0.1` 直连、本地 CMSIS-DAP TCP 探针桥和物理探针托管。
- 按槽位访问目标 UART、虚拟 COM、Raw UART TCP 和 Agent 串口 MCP。

KittyLink 自己的网关、固件产物、插件资源和用户文档统一使用 `kittylink-*` 命名。

## 工作原理

```text
                        2.4 GHz RadioLink（最多 8 个槽位）
目标板 A ◄── SWD/UART ── 接收端 A ──┐
目标板 B ◄── SWD/UART ── 接收端 B ──┼── 发送端（插在电脑 A USB）
目标板 C ◄── SWD/UART ── 接收端 C ──┘            │
                                                 │ kittylink-gateway
                                                 │ TCP 8765（局域网）
                              ┌──────────────────┴──────────────────┐
                              │                                     │
                          电脑 B（槽位 A）                    电脑 C（槽位 B）
```

发送端只有一套 2.4 GHz 射频和一套 DAP 执行资源，因此：

- 单台电脑连接一个接收端时，独占整条无线链路带宽。
- 多台电脑同时使用时，网关按槽位和批次 FIFO 调度，属于**数据包级并行**。
- 每个客户端最多保持 4 条 DAP 在途；同一槽位的连续请求聚合成一个批次，按 USB 命令顺序
  返回，后台 UART 请求由公平队列保证有界推进。
- 同一槽位同一时间只有一个活动租约；其他电脑可以进入 FIFO 等待队列，当前电脑断开或点击让出后，
  网关关闭旧会话并自动把租约交给队首。

## 主要功能

- Horco DAP_HS 真实引脚和分体式 SWDIO 方向控制。
- 8 槽 RadioLink 配对、别名、在线扫描、清除和掉线刷新。
- `0x87` 多槽 Hub：每个槽位保留独立 DAP 会话、SWD 时钟和远端状态。
- 4 深度 DAP 流水线：OpenOCD DAPP v1、插件连接、网关 USB 批处理和发送端 Hub 异步队列
  贯通，旧固件通过能力位自动退回单包模式。
- **原生 `0x8A` KittyFlash 边缘极速烧录（v0.3.0 新增）**：
  - 416 B STM32F407/F427 2 MB 双 Bank（最多 24 扇区，Bank 2 `SNB = s + 4`）片内 SRAM Flashloader，入口 `cpsid i` 屏蔽中断 + 干净 `DEMCR.VC_CORERESET` / `AIRCR.SYSRESETREQ` 复位挂起 + 冻结看门狗。
  - 硬件 CRC32 全扇区扫描实现**扇区级增量跳擦**（未改动扇区 0 擦除、0 传输、0 编程）+ 全 `0xFFFFFFFF` 空字跳过编程。
  - 4 深度在途流水线 + 8 KB Ping/Pong 双缓冲并行 + MEM-AP `TAR` 自增 SWD 块写 + 自适应堆协商 LZ4 压缩（`8 KB → 4 KB → 2 KB → 直传`）+ 非阻塞 `0x8A 0x05/0x06` 异步擦除轮询。
  - 已内置集成至 **EmberProbe 一键烧录**（`emberprobe.kittyLink.fastFlash`，默认开启，非 STM32F4 或旧接收端自动无感回退 OpenOCD），同时提供独立 CLI `kittylink-flash`（支持 `--dry-bench` 与 `--slots 0,1,2` 多槽位批量烧录）。
- `kittylink-gateway`：独占发送端 USB，提供 TCP 网关、认证令牌、槽位租约和公平调度。
- 同槽位 FIFO 排队与自动交接：A 正在烧录时 B、C 可以排队，A 让出后 B 接入，B 让出后 C 接入。
- 单电脑多槽接入：同一台电脑可同时持有多个接收端的虚拟探针，不需要为每个接收端准备物理探针。
- EmberProbe 虚拟 CMSIS-DAP TCP 探针：复用原版 OpenOCD、烧录、调试、RTT、采样、外设和 RTOS 功能。
- `0x88` 目标 UART：按槽位访问接收端 UART1（TX GPIO42 / RX GPIO41），支持参数配置和双向读写。
- 串口等待仲裁：同一槽位正在烧录、调试、RTT 或采样时，UART 返回等待，不打断当前操作。
- 远程虚拟 COM：电脑 B/C 可在 EmberProbe 中一键安装/配置 com0com 真实 COM 口。
- Raw UART TCP 与 Agent MCP 工具：未安装虚拟 COM 驱动时仍可读取目标串口。

## 硬件和接线

### 需要的设备

- 1 块作为发送端的 Horco DAP_HS ESP32-S3 板。
- 1–8 块作为接收端的同型号板。
- 需要调试的目标板。
- 电脑 A 与目标发送端之间使用支持数据传输的 USB 线。
- 电脑 A、B、C 在同一局域网（同一个路由器/交换机/热点）。

### Horco 引脚

| 功能 | ESP32-S3 GPIO | 说明 |
| --- | ---: | --- |
| K-A / BOOT | 0 | 下载模式 |
| K-B | 21 | 配对、清除、切槽 |
| UART1 TX | 42 | 目标串口 TX |
| UART1 RX | 41 | 目标串口 RX |
| SWCLK / TCK | 37 | 调试时钟 |
| SWDIO 输出 | 47 | 经 100 Ω 到目标 DIO |
| SWDIO 回读 | 35 | 仅输入 |
| SWDIO 方向 | 36 | SGM3157 控制 |
| nRESET | 40 | 低有效 |
| TDI / TDO | 39 / 38 | 当前 Horco 配置不启用 JTAG |
| WS2812 | 48 | 状态灯 |
| USB D- / D+ | 19 / 20 | 原生 USB |

目标 SWD 至少连接：

```text
SWCLK -> 目标 SWCLK
SWDIO -> 目标 SWDIO
GND   -> 目标 GND
```

如果需要复位控制，再把 `nRESET` 接到目标复位脚。

目标 UART 需要交叉连接：

```text
接收端 UART1 TX (GPIO42) -> 目标 RX
接收端 UART1 RX (GPIO41) <- 目标 TX
GND                      -> 目标 GND
```

## 第一步：给所有开发板烧录固件

发送端和所有接收端都烧录同一份 Radio 镜像：

```text
firmware/bin/kittylink-horco-s3-radio.bin
```

这是合并镜像，包含 bootloader、分区表和应用，烧录地址必须是 `0x0`。

### 方法 A：Windows Flash Download Tool

1. 让开发板进入下载模式：按住 K-A / GPIO0 上电，或使用 Horco 板原有的下载流程。
2. 打开 Flash Download Tool，选择 ESP32-S3。
3. 选择开发板对应的 COM 口，波特率可选 `460800` 或 `115200`。
4. 添加 `kittylink-horco-s3-radio.bin`，地址填写 `0x0`。
5. **勾选该文件前面的复选框**。
6. 点击 `START`，等待工具显示 `FINISH`。
7. 复位开发板，退出下载模式。

### 方法 B：esptool

```powershell
python -m esptool --chip esp32s3 -b 460800 `
  --before default_reset --after hard_reset write_flash `
  0x0 firmware\bin\kittylink-horco-s3-radio.bin
```

如果端口不是自动识别，增加 `-p COM5`：

```powershell
python -m esptool --chip esp32s3 -p COM5 -b 460800 `
  write_flash 0x0 firmware\bin\kittylink-horco-s3-radio.bin
```

### 校验固件

烧录前可和仓库根目录的 `SHA256SUMS` 对比：

```powershell
Get-FileHash firmware\bin\kittylink-horco-s3-radio.bin -Algorithm SHA256
Get-FileHash host\bin\kittylink-gateway.exe -Algorithm SHA256
```

> 不要把 `kittylink-horco-s3-wifi.bin` 当成 KittyLink 多槽镜像。Wi-Fi 镜像是独立备用模式，
> 烧录后 0x87 Hub 和 KittyLink 网关不可用，需要重新烧回 Radio 镜像。

## 第二步：在电脑 A、B、C 安装 EmberProbe

三台电脑都需要安装带 KittyLink 适配的 EmberProbe 插件。当前发布包为：

```text
KittyLink-EmberProbe-0.9.22-win32-x64.vsix
```

在 VS Code 中安装：

```powershell
code --install-extension KittyLink-EmberProbe-0.9.22-win32-x64.vsix
```

也可以在 VS Code 扩展面板中使用“从 VSIX 安装”，然后重载窗口。

连接 KittyLink 前，先在 EmberProbe 的“MCU 配置 → 硬件后端”选择 **OpenOCD**。
KittyLink 虚拟探针走 OpenOCD 的 CMSIS-DAP TCP 路径，`probe-rs` 和 `Near-DAP` 后端不能复用该虚拟探针。

## 第三步：配置电脑 A（发送端）

电脑 A 是唯一连接发送端 USB 的电脑，也是唯一运行 `kittylink-gateway` 的电脑。

### 1. 连接发送端

用 USB 数据线把发送端接到电脑 A。推荐只接一块发送端，避免网关误选。

如果电脑 A 同时连接了多块探针，可以在启动网关时选择发送端 USB 序列号，或者使用命令行：

```powershell
.\host\bin\kittylink-gateway.exe --serial <发送端序列号> --listen 0.0.0.0:8765
```

### 2. 启动网关

在电脑 A 的 EmberProbe 侧栏打开 **KittyLink** 卡片，点击“启动网关”。

插件会自动启动随扩展打包的 `kittylink-gateway.exe`，并显示：

- 本机监听地址，例如 `0.0.0.0:8765`。
- 电脑 B/C 应填写的局域网地址，例如 `192.168.1.20:8765`。
- 六位一次性配对码。

也可以手动启动：

```powershell
.\host\bin\kittylink-gateway.exe --listen 0.0.0.0:8765
```

固定配对码：

```powershell
.\host\bin\kittylink-gateway.exe --fixed-pair-code 123456 --listen 0.0.0.0:8765
```

在插件里设置固定配对码后，需要重启网关才会生效。

> `0.0.0.0:8765` 是电脑 A 的监听地址，不是电脑 B/C 的连接地址。
> 电脑 B/C 必须填写电脑 A 的实际局域网 IP，例如 `192.168.1.20:8765`。

如果电脑 B/C 连不上，检查 Windows 防火墙是否允许 `kittylink-gateway.exe` 的 TCP `8765` 入站，
并确认三台电脑在同一个网段。

### 3. 添加和配对接收端

接收端不需要连接电脑 USB，只需要：

- 接上目标板供电，或使用独立电源；
- 天线和无线链路正常；
- 已烧录同一份 Radio 固件。

在电脑 A 的 KittyLink 卡片中点击“添加接收端”：

1. 选择 A、B、C 对应的槽位，或选择“下一个空槽”。
2. 发送端会进入指定槽位的等待配对状态。
3. 在 10 秒内短按目标接收端的 K-B / GPIO21，然后松手。
4. 接收端 LED 快速闪烁表示正在参与配对。
5. 配对成功后接收端 LED 显示绿色就绪状态，卡片显示槽位在线状态和 RSSI。

也可以控制接收端本机手势：

- 未配置时：短按 K-B 后松手，参与当前配对。
- 已配置时：按住 K-B 约 3 秒后松手，重新配对当前槽位。
- 按住 K-B 约 6 秒，清除接收端本机配对身份。
- 已配对发送端上短按 K-B 可切换当前槽位（辅助功能，日常建议使用插件槽位列表）。

配对完成后，可以在插件中“重命名接收端”设置 A/B/C 等别名。

## 第四步：配置电脑 B、C（远程客户端）

电脑 B、C 不需要连接发送端 USB，也不需要运行 `kittylink-gateway.exe`。

### 1. 登录网关

在电脑 B 或 C 的 EmberProbe 侧栏打开 KittyLink 卡片，点击“登录网关”或“连接接收端”。

输入电脑 A 的局域网地址：

```text
192.168.1.20:8765
```

首次连接时输入电脑 A 网关显示的六位配对码。连接成功后插件会保存持久令牌，后续不需要重复输入配对码。

如果无法登录，先在电脑 B/C 验证网络：

```powershell
ping 192.168.1.20
Test-NetConnection 192.168.1.20 -Port 8765
```

### 2. 选择接收端槽位

在槽位列表中选择目标接收端。每个槽位同一时间只允许一台电脑实际烧录或调试：

- 槽位在线且空闲：可以连接。
- 槽位被其他电脑占用：仍可点击排队；卡片显示当前排队人数和自己的队列位置。
- 当前使用者点击“已连接 · 点击让出”或“断开”后，网关完成旧会话清理并自动交给队首。
- 排队中的电脑可以再次点击该槽位取消排队，不会影响当前使用者。
- 槽位离线或状态未知：检查接收端供电、距离和配对状态。

连接成功后：

- 侧栏显示已连接槽位和本地 CMSIS-DAP TCP 端口。
- “调试器配置”中出现 `KittyLink CMSIS-DAP` 虚拟探针。
- 插件会把虚拟探针作为当前探针。
- 电脑 A 的网关继续持有发送端 USB，不需要人工切换。

需要同一台电脑同时读取多个接收端时，在已连接一个槽位后点击“连接全部在线”。插件会为其他
空闲且已配对的接收端分别建立客户端连接、独占租约和虚拟探针。Agent 可通过 `probe_list`
看到多个 `kittylink-slot-N` 探针，并使用 `probe_select` 选择不同接收端读取；所有槽位共享
发送端的单套射频，由网关按无线命令公平调度。

## 第五步：烧录和调试目标 MCU

电脑 B/C 连接 KittyLink 槽位后，后续操作和真实 CMSIS-DAP 探针基本一致：

1. 在 EmberProbe 中选择 MCU 目标脚本或芯片配置。
2. 选择要烧录的 ELF/HEX/BIN。
3. 点击 EmberProbe 下载或按 F5 启动调试。
4. 使用 RTT、变量采样、外设寄存器、RTOS 任务和数据断点等原有功能。

烧录或调试失败时，按顺序检查：

1. 当前 VS Code 窗口是否仍显示 KittyLink 已连接。
2. 目标是否上电，SWCLK/SWDIO/GND 接线是否正确。
3. 当前 EmberProbe 硬件后端是否为 **OpenOCD**。
4. 是否使用了未包含 CMSIS-DAP TCP 补丁的外部 OpenOCD；建议使用插件自带 OpenOCD。
5. 目标槽位是否被其他电脑占用。
6. 如果是本地 TCP 桥错误，断开后重新执行 `KittyLink: 连接接收端`。

## 第六步：目标 UART、虚拟 COM 和 Agent 实时读取

### 1. 接线和参数

接收端的目标串口使用 UART1：

```text
GPIO42 TX -> 目标 RX
GPIO41 RX <- 目标 TX
GND       -> 目标 GND
```

默认参数为 `115200 8N1`。在 KittyLink 卡片中点击“配置串口”，或通过 Agent MCP 调用：

```json
{
  "baud": 115200,
  "dataBits": 8,
  "parity": "none",
  "stopBits": 1
}
```

目标串口参数由插件发送到接收端生效，不是在 Windows 虚拟 COM 的另一端改 DCB 就会自动同步。

### 2. 创建真实虚拟 COM

1. 在电脑 B/C 连接 KittyLink 槽位。
2. 在 KittyLink 卡片点击“创建 VOFA/Agent 虚拟 COM”。
3. 确认下载官方签名的 com0com 3.0.0.0，并在 Windows UAC 提示中允许一次管理员授权。
4. 插件会创建一对 COM 端口，并显示：
   - VOFA、外部串口工具和 Agent 使用的外部 COM 口；
   - EmberProbe 内部桥接使用的 COM 口。
5. VOFA、串口调试助手、pyserial 或 Agent 打开面板显示的**外部 COM 口**
   （`clientPort`），即可像使用真实发送端串口一样读取日志和发送数据。
6. 不要打开 EmberProbe 内部 COM 口（`bridgePort`）。面板上的“复制 COM 口”
   会复制供外部工具使用的外部 COM 口。

VOFA 直接选择该 COM 口即可，不需要改走 UART TCP。目标串口参数仍由 KittyLink 面板配置，
VOFA 中选择相同参数即可；在 VOFA 中修改波特率不会同步修改接收端 UART1。
使用期间 VS Code 扩展需要保持运行，同一个外部 COM 口同一时间只能由一个外部程序打开。

虚拟 COM 是字节流级串口，适合日志、命令行和 Agent 实时读取。它不提供物理 UART 的全部 Modem
控制线、RTS/CTS 硬件流控、Break 和 UART 错误状态。

### 3. 不安装驱动时的读取方式

未安装 com0com 驱动时，KittyLink 仍提供本地 Raw UART TCP 地址：

```text
127.0.0.1:<端口>
```

同时 Agent 可以使用 EmberProbe MCP 工具：

- `uart_status`：查看串口状态、端口、参数和缓冲。
- `uart_configure`：设置目标串口参数。
- `uart_read`：读取目标 UART 数据，可设置读取长度和等待超时。
- `uart_write`：发送数据到目标 UART。
- `uart_close`：停止当前 UART 会话。

### 4. 串口和烧录/调试的仲裁

同一槽位正在烧录、调试、RTT 或实时采样时：

- UART 请求返回“等待探针空闲”；
- 不会打断当前烧录或调试；
- 其他接收端槽位不受影响；
- 当前操作结束后，UART 自动恢复读取。

如果目标板在探针忙碌期间高速持续打印，接收端 2 KB UART 接收环可能丢掉最旧数据。
这是为了避免串口抢占无线调试链路；需要完整日志时，应在稳定采样或调试结束后再捕获。

## 日常使用流程

### 电脑 A

1. 插好发送端 USB、接收端电源和目标板。
2. 打开 EmberProbe，确认 KittyLink 网关在运行。
3. 确认接收端槽位在线；如有新接收端，执行“添加接收端”。

### 电脑 B/C

1. 打开已安装 KittyLink 适配 EmberProbe 的 VS Code 工作区。
2. 点击“连接接收端”，填写电脑 A 的局域网地址。
3. 选择空闲槽位。
4. 烧录、调试、RTT 或读取 UART。
5. 使用结束后断开 KittyLink，释放槽位给其他电脑。

如果多名队员维护同一块主控，不需要反复让对方退出网关。B、C 直接点击同一槽位进入队列；
A 完成烧录后点击已连接槽位即可让出，B 会自动接入，之后 B 再让出便轮到 C。

## 常见问题排查

| 现象 | 检查项 |
| --- | --- |
| 网关报 `0x87 Hub` 不支持 | 发送端或接收端刷了旧固件，或者刷成了 Wi-Fi 镜像。发送端和所有接收端都必须刷 `kittylink-horco-s3-radio.bin` |
| 网关输出 `Target UART over KittyLink: unavailable` | 发送端/接收端固件不是当前 Radio 版本；确认两端都更新到了包含 `0x88` 的固件 |
| 电脑 B/C 输入 `0.0.0.0:8765` 没反应 | `0.0.0.0` 只是电脑 A 的监听地址；改填电脑 A 的局域网 IP；检查防火墙 TCP 8765 |
| 接收端一直离线/状态未知 | 检查接收端供电、是否已配对、是否被其他电脑占用、距离和天线；点击刷新槽位 |
| 槽位显示忙碌 | 另一台电脑正在烧录或调试；可以直接点击排队，当前使用者点击让出后会自动交接 |
| 无法选择 KittyLink 虚拟探针 | 确认电脑 B/C 已连接接收端，硬件后端为 OpenOCD，并重载 VS Code |
| OpenOCD 报 `unable to find a matching CMSIS-DAP device` | 当前不是 KittyLink 本地 TCP 桥路径；确认驱动/固件/OpenOCD 版本，重新连接槽位，不要误把它归因于电脑 B/C 没有插 USB 探针 |
| 烧录失败 | 检查目标供电、SWD 接线、槽位在线、没有其他电脑占用；确认插件使用自带 OpenOCD 和 CMSIS-DAP TCP 补丁 |
| 虚拟 COM 没出现 | 点击“创建 VOFA/Agent 虚拟 COM”，完成 UAC；或查看设备管理器中的 com0com 端口；也可以先用 Raw UART TCP / MCP |
| 串口没有输出或乱码 | 检查 TX/RX 交叉、共地；在 KittyLink 面板或 `uart_configure` 设置正确波特率、数据位、校验和停止位 |
| 串口状态显示等待 | 同一槽位正在烧录、调试、RTT 或采样；这是正常仲裁，等当前操作结束会自动恢复 |
| 无线和 Wi-Fi 能不能同时用 | 不能。RadioLink 镜像和 Wi-Fi 镜像是互斥备用模式，需要重新烧录镜像切换 |

## 固定配对码与安全

- 默认网关使用一次性六位配对码；首次认证后签发持久令牌。
- 设置固定配对码后，所有客户端可以先输入固定码获取持久令牌。
- 修改固定配对码后需要重启网关。
- “清除已授权电脑”会使所有现有令牌失效，客户端需要重新输入配对码。
- 除非是在隔离实验网络，否则不要使用 `--no-auth`。
- 建议只在可信局域网使用，并在电脑 A 防火墙只开放必要的 TCP 8765 端口。

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `firmware/esp32sx` | Horco ESP32-S3 固件工程 |
| `firmware/common`, `firmware/tests` | 固件公共代码和宿主单元测试 |
| `third_party/xrdap-core` | 多槽 RadioLink、0x87 Hub、0x88 UART、采样与厂商协议 |
| `third_party/libxr` | 固件依赖（含 ESP-IDF 5.5.6 GDMA 兼容修复） |
| `host/kittylink-gateway` | 电脑 A 的 USB→LAN 网关 |
| `host/xrdap` | 网关使用的主机协议库 |
| `firmware/bin` | 已编译的 Radio / Wi-Fi 合并镜像 |
| `host/bin` | Windows x64 网关程序 |
| `scripts` | 固件和网关构建脚本 |
| `docs` | 硬件、烧录、架构、兼容性文档 |
| `docs/COMPATIBILITY.md` | EmberProbe 功能兼容性与边界 |

## 从源码构建

需要：

- ESP-IDF 5.5.6
- Rust 1.85 或更新版本

完整构建：

```powershell
.\scripts\build-all.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

只构建并测试主机网关：

```powershell
cd host
cargo test -p kittylink-gateway
cargo build --release -p kittylink-gateway
```

构建固件：

```powershell
.\scripts\build-firmware.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

## 验证边界

自动化测试已覆盖：

- Horco SWD 分体引脚电气约束。
- 多槽配对持久化、按键手势、LED 状态。
- 两槽 Hub 交错转发、独立会话。
- 网关配对码、持久令牌、独占租约、同槽 FIFO 排队交接、TCP 转发和公平调度。
- UART `WAIT` 门控、不同槽位独立 DAP/UART、0x88 协议长度和参数校验。
- EmberProbe 虚拟 CMSIS-DAP TCP 桥、OpenOCD TCP 参数继承、目标扫描和部署身份。
- ESP-IDF 5.5.6 下 Radio 与 Wi-Fi 两个固件镜像的完整编译、链接和合并。

无线距离、板间吞吐、真实目标 Flash/GDB/RTT、目标 UART 长时间稳定性和不同供电/接线条件
仍需实物验收。

## 相关文档

- [docs/BOARD.md](docs/BOARD.md)：Horco 引脚和硬件映射
- [docs/FLASHING.md](docs/FLASHING.md)：固件烧录
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)：系统架构
- [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md)：EmberProbe 功能兼容性
- [docs/ROBOMASTER_OPEN_SOURCE.md](docs/ROBOMASTER_OPEN_SOURCE.md)：RoboMaster 开源项目说明

## 许可证

Apache-2.0。第三方来源和本地修改见 `third_party/UPSTREAM.md`。
