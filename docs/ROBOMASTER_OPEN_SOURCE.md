# KittyLink：面向 RoboMaster 战队的一主多从无线调试与烧录平台

> 本文档用于 RoboMaster 开源项目申报、战队内部技术分享和公开仓库说明。
> 内容以 KittyLink 当前公开代码和可复现实验为准，不将尚需实物验收的能力描述为已完成指标。

## 项目信息

| 项目 | 内容 |
| --- | --- |
| 项目名称 | KittyLink |
| 项目类型 | 嵌入式调试工具、无线通信、开源上位机与固件 |
| 主要硬件 | Horco DAP_HS ESP32-S3 |
| 目标 MCU | 支持 CMSIS-DAP/SWD 的 Cortex-M 等调试目标 |
| 核心能力 | 一主多从无线调试、远程烧录、目标 UART、虚拟 COM、Agent 接入 |
| 主仓库 | <https://github.com/youyucat/KittyLink> |
| EmberProbe 适配 PR | <https://github.com/BakeSheep/EmberProbe-MCU-Flash-Debug/pull/88> |
| KittyLink 许可证 | Apache-2.0 |
| EmberProbe 适配代码许可证 | MIT |

## 项目摘要

KittyLink 是一套面向 RoboMaster 战队和嵌入式开发团队的一主多从无线调试方案。电脑 A
通过 USB 连接一块 Horco DAP_HS ESP32-S3 发送端，最多 8 块接收端通过 2.4 GHz 私有链路
连接不同目标板。电脑 A 在本机使用发送端的同时，电脑 B、C 可以通过局域网共享这块发送端，
分别选择不同接收端槽位进行烧录、OpenOCD 调试、RTT、变量采样、外设访问、RTOS 查看和目标
UART 实时读取。

项目重点解决以下问题：

- 战队只有少量无线 DAP 探针时，多名队员仍可分别调试不同的机器人分系统板。
- 交换探针、拔插 USB 和人工确认 COM 口会打断调试节奏。
- 实验室电脑、调车电脑和个人笔记本之间难以共享同一套调试链路。
- 远程调试不仅要能烧录，还要能读取 RTT、内存和目标串口日志，并能被 Agent 使用。
- 同一接收端必须独占，避免两名队员同时操作同一目标板导致状态互相破坏。
- 多名队员可以针对同一接收端排队；当前队员点击让出后，网关按 FIFO 顺序自动交给下一人。

KittyLink 不是把一块发送端复制成多块独立探针。发送端只有一套 2.4 GHz 射频和一套 DAP
转发资源，因此多电脑并行属于**槽位隔离、命令级公平分时**：不同电脑可以操作不同接收端，
同一接收端同一时间只允许一台电脑实际占用，但其他电脑可以进入 FIFO 队列等待交接。

## 技术来源与组成

KittyLink 使用 XR-DAP 开源生态的 CMSIS-DAP、SWD、RadioLink 等基础实现，并复用
`third_party/xrdap-core` 与 `host/xrdap` 作为上游依赖：

| 层次 | 来源 | 作用 |
| --- | --- | --- |
| 上游探针基础 | `third_party/xrdap-core` 等 XR-DAP 开源代码 | CMSIS-DAP、SWD、RadioLink、多槽会话、采样和厂商命令基础 |
| 上游主机库 | `host/xrdap` | USB 访问、控制命令、采样和主机侧协议 |
| KittyLink 资源层 | KittyLink 自有代码 | KLY1 网关、认证、独占租约、FIFO 队列、公平调度和自动交接 |
| KittyLink 接入层 | KittyLink 与 EmberProbe 适配 | 局域网连接、虚拟 CMSIS-DAP TCP、目标 UART、虚拟 COM 和 Agent MCP |

上游代码保留原名称、许可证和来源说明；KittyLink 自己的网关、固件文件、插件资源和面向
用户的文档统一使用 `kittylink-*` 名称。

## RoboMaster 场景价值

RoboMaster 机器人通常包含底盘、云台、发射机构、裁判系统接口、超级电容、传感器和视觉协处理器
等多个子系统。开发阶段经常需要同时连接多块控制板，并进行以下工作：

- 一名电控队员在调车电脑上连接发送端，持续为整车联调保留无线烧录和调试入口。
- 算法或视觉队员在另一台电脑上远程连接云台、视觉协处理板或传感器板，不必把探针从整车上拆下。
- 测试队员通过虚拟 COM 或 Agent MCP 读取目标 UART 日志，同时不打断调试队员的烧录或 RTT。
- 不同队员可分别占用接收端 A、B、C，网关保证各槽位的 DAP 会话、SWD 时钟和远端状态互不清除。
- 在实验室、备赛区和赛场调试网络内，无需给每台电脑重复配置 USB 探针。

建议将不同接收端固定分配给不同子系统，例如槽位 0 对应底盘、槽位 1 对应云台、槽位 2
对应发射机构或传感器板，并在插件中设置清晰别名，减少现场误操作。

## 主要功能

- 1 个发送端、最多 8 个接收端槽位。
- 发送端和接收端使用同一份 Radio 固件，部署简单。
- 多电脑通过局域网访问电脑 A 的网关。
- 每台电脑独立占用接收端槽位，提供独占活动租约；被占用槽位可以排队，当前使用者让出后自动交接。
- 同一槽位支持 FIFO 等待队列，当前使用者断开或让出后自动交接，排队者也可以取消。
- 每个槽位保留独立 DAP 会话、SWD 时钟和远端状态。
- 兼容 EmberProbe 的 OpenOCD 烧录、调试、RTT、变量采样、外设和 RTOS 功能。
- 通过 CMSIS-DAP TCP 虚拟探针复用原版 OpenOCD，无需修改 OpenOCD 工程。
- 支持目标 UART1 双向读写与参数配置，默认 `115200 8N1`。
- 支持 Raw UART TCP 和 Agent MCP 串口工具。
- Windows 下可安装 com0com 虚拟 COM 对，让 Agent、串口终端或 `pyserial` 像真实 COM 口一样访问目标串口。
- 同一槽位探针忙碌时，UART 请求返回等待，不打断烧录、调试、RTT 或采样。
- 网关支持一次性或固定六位配对码、持久令牌和授权撤销。
- 插件侧栏提供接收端槽位、连接状态、配对、别名、串口和网关状态管理。
- 同一台电脑可同时连接多个接收端槽位，并为每个槽位创建独立虚拟 CMSIS-DAP 探针。

## 系统架构

```mermaid
flowchart LR
    subgraph Receivers["接收端与目标板"]
        RA["接收端 A"] --> TA["目标板 A"]
        RB["接收端 B"] --> TB["目标板 B"]
        RC["接收端 C"] --> TC["目标板 C"]
    end

    TX["发送端<br/>USB 连接电脑 A"]
    GW["kittylink-gateway<br/>认证、租约、公平调度"]
    PA["电脑 A<br/>本机回环"]
    PB["电脑 B<br/>局域网客户端"]
    PC["电脑 C<br/>局域网客户端"]

    RA <-->|"2.4 GHz RadioLink"| TX
    RB <-->|"2.4 GHz RadioLink"| TX
    RC <-->|"2.4 GHz RadioLink"| TX
    TX <--> GW
    PA <-->|"127.0.0.1:8765"| GW
    GW <-->|"TCP 8765 / KLY1"| PB
    GW <-->|"TCP 8765 / KLY1"| PC
```

### 数据路径

```text
EmberProbe / OpenOCD
  -> 本地 CMSIS-DAP TCP 桥
  -> KittyLink KLY1 TCP 帧
  -> kittylink-gateway
  -> USB DAP 0x87 Hub 命令
  -> 发送端 HubHost[slot]
  -> 2.4 GHz RadioLink
  -> 指定接收端槽位
  -> 目标板 SWD 或目标 UART
```

### 关键设计

1. **KLY1 网关协议**  
   网关使用带长度和类型的二进制帧，提供 Hello、Lease、Release、Slots、DAP、Ping、
   Manage 和 UART 操作。认证与数据转发由同一 TCP 连接承载。

2. **0x87 多槽 Hub**  
   发送端通过 USB 厂商命令 `0x87` 转发带槽位编号的 DAP 包。每个槽位保存独立会话，
   关闭或切换一个槽位不会清除其他槽位的 DAP 状态。

3. **0x88 目标 UART**  
   通过 Hub 按槽位访问接收端 UART1，提供能力查询、参数设置、双向交换和关闭操作。
   UART 属于 Bulk 流，网关使用公平队列，避免被高频 DAP 请求饿死。

4. **独占租约与排队交接**

   客户端连接槽位前必须获取活动租约。同一槽位已有客户端时，新客户端进入 FIFO 等待队列，
   不会产生两个人同时写同一目标板的情况；当前持有者释放或断线后，网关按队列顺序自动交接。

5. **探针忙碌仲裁**  
   同一槽位存在活跃的 DAP、烧录、RTT 或采样时，UART 返回等待。其他槽位可以继续访问，
   互不阻塞。

6. **虚拟 CMSIS-DAP 探针**  
   EmberProbe 在本机创建 CMSIS-DAP TCP 桥，OpenOCD 将它视为普通 CMSIS-DAP 探针。
   因此电脑 B、C 不需要在本地插入物理探针。

## 硬件组成

### 推荐配置

- 1 块 Horco DAP_HS ESP32-S3 作为发送端。
- 1 至 8 块同型号 Horco DAP_HS ESP32-S3 作为接收端。
- 每块接收端连接一块需要调试的目标板。
- 电脑 A 使用支持数据传输的 USB 线与发送端连接。
- 电脑 A、B、C 位于同一个局域网或同一个可信热点。

### Horco DAP_HS 引脚映射

| 功能 | ESP32-S3 GPIO | 说明 |
| --- | ---: | --- |
| K-A / BOOT | 0 | 下载模式 |
| K-B | 21 | 配对、清除、切槽 |
| UART1 TX | 42 | 接收端发送到目标 RX |
| UART1 RX | 41 | 接收端接收目标 TX |
| SWCLK / TCK | 37 | SWD 调试时钟 |
| SWDIO 输出 | 47 | 经 100 Ω 电阻到目标 DIO |
| SWDIO 回读 | 35 | 仅输入 |
| SWDIO 方向控制 | 36 | 控制 SGM3157 模拟开关 |
| nRESET | 40 | 低有效复位 |
| TDI / TDO | 39 / 38 | 当前 Horco 配置不启用 JTAG |
| WS2812 | 48 | 状态灯 |
| USB D- / D+ | 19 / 20 | ESP32-S3 原生 USB |

SWD 至少连接：

```text
SWCLK -> 目标 SWCLK
SWDIO -> 目标 SWDIO
GND   -> 目标 GND
```

需要自动复位时再连接：

```text
nRESET -> 目标复位脚
```

目标 UART 需要交叉连接：

```text
接收端 UART1 TX（GPIO42） -> 目标 RX
接收端 UART1 RX（GPIO41） <- 目标 TX
GND                       -> 目标 GND
```

详细硬件依据见 [BOARD.md](BOARD.md)。

## 固件与软件组成

### 固件

- `firmware/bin/kittylink-horco-s3-radio.bin`
  - 多槽 RadioLink 镜像。
  - 发送端和所有接收端都必须烧录这一份镜像。
  - 已包含 bootloader、分区表和应用，烧录地址为 `0x0`。
- `firmware/bin/kittylink-horco-s3-wifi.bin`
  - 互斥的单机 Wi-Fi 备用镜像。
  - 不包含 KittyLink 多槽 Hub，不能用于本文的一主多从模式。

RadioLink 与 Wi-Fi 共用 ESP32-S3 的同一套 2.4 GHz 射频硬件，因此两者是互斥模式，不能同时运行。

### 上位机与插件

- `host/kittylink-gateway`
  - Rust 实现的 USB 到局域网网关。
  - 负责认证、令牌、槽位租约、DAP/UART 转发和公平调度。
- EmberProbe 适配版本
  - 提供 KittyLink 侧栏、虚拟 CMSIS-DAP TCP 桥、目标 UART 会话和 Agent MCP 工具。
  - 当前公开发布包为 `win32-x64`。
- 虚拟 COM
  - Windows 下使用官方签名的 com0com 3.0.0.0 创建真实 COM 端口对。
  - 首次安装需要一次 UAC 管理员授权。

## 快速开始

### 1. 烧录所有开发板

发送端和所有接收端都烧录：

```text
firmware/bin/kittylink-horco-s3-radio.bin
```

使用 Flash Download Tool 时，文件地址填写 `0x0` 并勾选该文件。使用 `esptool` 时：

```powershell
python -m esptool --chip esp32s3 -p COM5 -b 460800 `
  --before default_reset --after hard_reset write_flash `
  0x0 firmware\bin\kittylink-horco-s3-radio.bin
```

### 2. 安装 EmberProbe

在电脑 A、B、C 安装带 KittyLink 适配的 EmberProbe VSIX，然后在
“MCU 配置 → 硬件后端”选择 **OpenOCD**。

```powershell
code --install-extension KittyLink-EmberProbe-0.9.22-win32-x64.vsix
```

### 3. 配置电脑 A 的发送端网关

1. 用 USB 数据线将发送端连接到电脑 A。
2. 打开 EmberProbe 侧栏中的 KittyLink 卡片。
3. 点击“启动网关”。
4. 记下插件显示的局域网地址和六位配对码。

`0.0.0.0:8765` 是监听地址，不是电脑 B、C 要输入的地址。电脑 B、C 应输入电脑 A 的真实
局域网地址，例如 `192.168.1.20:8765`。

### 4. 配对接收端

接收端只需要供电和无线链路，不需要连接电脑 USB。

1. 在电脑 A 的 KittyLink 卡片点击“添加接收端”。
2. 选择 A、B、C 对应的槽位，或选择“下一个空槽”。
3. 在 10 秒内短按目标接收端的 **K-B / GPIO21** 按键并松手。
4. 接收端 LED 快速闪烁，表示正在配对。
5. 配对成功后 LED 显示绿色就绪状态，电脑 A 的槽位列表显示在线状态和 RSSI。

接收端不需要在电脑上操作“A 键”或“B 键”。配对按键位于接收端开发板本体，业务配对使用
K-B / GPIO21；K-A / GPIO0 仅用于下载模式。

### 5. 电脑 B、C 连接槽位

1. 在电脑 B 或 C 打开 KittyLink 卡片。
2. 点击“登录网关”或“连接接收端”。
3. 输入电脑 A 的局域网地址。
4. 首次连接输入电脑 A 显示的六位配对码。
5. 选择空闲的接收端槽位。

连接成功后，插件会保存持久令牌，并创建本地 CMSIS-DAP TCP 虚拟探针。电脑 B、C 不需要
在本地插入物理发送端。

如果一台电脑需要同时读取多个目标板，在连接首个槽位后点击“连接全部在线”。插件会为其他
空闲在线槽位创建独立客户端连接和虚拟探针；Agent 可通过 `probe_list` 看到多个
`kittylink-slot-N`，再用 `probe_select` 切换并读取对应目标。发送端射频仍由网关统一调度。

### 6. 烧录、调试和读取 UART

- 烧录、OpenOCD 调试、RTT、采样、外设和 RTOS：使用 EmberProbe 原有入口。
- 目标 UART：在 KittyLink 卡片配置参数，或由 Agent 调用 `uart_configure`、`uart_read`、
  `uart_write` 等 MCP 工具。
- 真实虚拟 COM：在电脑 B 或 C 点击“创建 VOFA/Agent 虚拟 COM”，然后让 VOFA、
  外部串口工具或 Agent 打开插件显示的 **外部 COM 口**。插件内部占用另一端 COM，
  无需把 VOFA 改成 TCP。
- 无驱动备用方式：使用插件显示的本地 Raw UART TCP 地址。

## 并发与性能说明

发送端只有一套射频和一套 USB DAP 转发路径，因此系统采用以下策略：

1. **不同槽位独立会话**  
   每个槽位保留独立的 DAP 连接、SWD 时钟、采样状态和远端会话。

2. **不同电脑独占不同槽位**  
   电脑 B 使用槽位 A 时，电脑 C 可以同时使用槽位 B；槽位分配由网关租约管理。

3. **交互命令优先**  
   RTT、内存读取、寄存器和断点等交互命令优先服务，降低调试操作延迟。

4. **批量传输公平调度**  
   Flash 编程和 UART Bulk 流不能被低频饿死，也不能无限阻塞交互命令。

5. **包长安全钳制**  
   0x87 Hub 帧总长为 1024 字节，Hub 头占 5 字节，因此 DAP 单包上限为 1019 字节。
   KittyLink 会在固件、网关、客户端和 TCP 桥多层钳制 `DAP_Info(0xFF)` 返回值，避免
   OpenOCD 发出超过 Hub 容量的 Flash 包。

6. **复用射频绑定**  
   连续操作同一槽位时复用已激活的射频绑定；只有当前绑定槽位的配置发生变化或射频重启后，
   才重新执行绑定流程。

7. **本机回环直连**  
   电脑 A 默认通过 `127.0.0.1` 访问本机网关，不经过局域网地址和防火墙路径。

RoboMaster 现场建议：

- 优先使用同一交换机或高质量路由器，避免让多台电脑跨复杂代理和虚拟网卡连接。
- 将接收端固定在车体不易触碰的位置，避免天线被金属结构遮挡。
- 烧录前暂停同槽位的 RTT 或串口高频读取。
- 调试结束后主动断开 KittyLink，释放槽位给其他队员。
- 不把多个接收端同时设置成相同别名，防止现场误选。

## 安全设计

- 默认使用一次性六位配对码，认证成功后签发持久令牌。
- 可选固定配对码，方便固定实验室设备，但修改后必须重启网关。
- “清除已授权电脑”会使现有令牌失效。
- 每个槽位使用独占租约，不允许两台电脑同时写同一接收端。
- 同一槽位的 UART 不会抢占正在进行的烧录、调试、RTT 或采样。
- 建议只在可信局域网内使用，不要使用 `--no-auth`，并在电脑 A 防火墙只开放必要的 TCP 8765 端口。

## 自动化验证

当前仓库和适配插件已覆盖以下自动化检查：

- Horco SWD 分体引脚和 SGM3157 方向控制约束。
- 多槽配对持久化、掉线刷新、按键手势和 LED 状态。
- 0x87 Hub 随机槽位交错、槽位独立会话和同槽位射频绑定复用。
- 插件/网关/发送端 4 深度 DAP 流水线顺序、批量 USB 提交和 CSMA 模拟吞吐回归。
- 0x88 UART 协议长度、参数校验、忙碌等待和跨槽位独立性。
- 网关配对码、持久令牌、槽位租约、公平调度和 TCP 转发。
- DAP_Info 包长钳制以及 1019 字节 DAP_TransferBlock 路径。
- 旧发送端缺少 Hub pipeline 能力位 bit10 时自动退回单包模式。
- EmberProbe CMSIS-DAP TCP 桥、OpenOCD 参数继承、虚拟探针和侧栏交互。
- ESP-IDF 5.5.6 下 Radio 与 Wi-Fi 镜像的完整编译、链接和合并。
- EmberProbe 快速测试、类型检查、ESLint 和格式检查。

自动化测试不能替代真实硬件验收。无线距离、复杂电磁环境下的吞吐、不同目标芯片的烧录稳定性、
GDB/RTT 长时间运行、UART 长时间日志和多电脑同时访问仍需结合具体 RoboMaster 机器人验收。

## 已知边界

- 多电脑是共享单射频的分时并行，不是多套射频同时发射。
- 虚拟 COM 是字节流级桥接，不完整支持 RTS/CTS 硬件流控、Break 和全部 UART 错误状态。
- 同一槽位探针忙碌时，UART 会等待；高速日志可能在接收端 2 KB 环形缓冲中丢弃最旧数据。
- RadioLink 镜像和 Wi-Fi 备用镜像互斥，切换模式需要重新烧录。
- KittyLink 虚拟探针当前要求 EmberProbe 使用 OpenOCD 后端，不适用于 `probe-rs` 或 Near-DAP 后端。
- 当前公开的 VSIX 和预编译网关为 `win32-x64`。其他平台需要自行构建并完成验证。

## 从源码构建

环境要求：

- ESP-IDF 5.5.6
- Rust 1.85 或更新版本
- Node.js 24.x
- Visual Studio Code 1.85 或更新版本

构建 KittyLink 固件和网关：

```powershell
.\scripts\build-all.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

只测试网关：

```powershell
cd host
cargo test -p kittylink-gateway
```

运行 KittyLink 固件宿主测试：

```powershell
cmake -S firmware/tests -B build-tests
cmake --build build-tests --config Release
ctest --test-dir build-tests -C Release --output-on-failure
```

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `firmware/esp32sx` | Horco ESP32-S3 固件工程 |
| `firmware/common` | 公共协议、控制、UART 和 SWD 代码 |
| `firmware/tests` | 固件宿主单元测试 |
| `third_party/xrdap-core` | 多槽 RadioLink、0x87 Hub、0x88 UART 和采样协议 |
| `third_party/libxr` | 固件依赖 |
| `host/kittylink-gateway` | USB 到局域网网关 |
| `host/xrdap` | 主机协议库 |
| `firmware/bin` | 已编译合并镜像 |
| `host/bin` | Windows x64 网关程序 |
| `docs` | 架构、硬件、烧录、兼容性和开源说明 |

## 文档入口

- [README](../README.md)：完整使用教程
- [硬件映射](BOARD.md)：Horco 引脚和电气约束
- [系统架构](ARCHITECTURE.md)：KLY1、0x87 和调度设计
- [固件烧录](FLASHING.md)：Radio 与 Wi-Fi 镜像说明
- [兼容性边界](COMPATIBILITY.md)：EmberProbe 功能范围和限制

## 开源许可证与第三方说明

- KittyLink 主体代码使用 **Apache License 2.0**。
- EmberProbe 适配代码遵循原项目的 **MIT License**。
- ESP-IDF、LibXR、xrdap-core 及其他第三方组件保留各自许可证和版权声明。
- 分发固件、网关二进制或修改后的插件时，应保留 `LICENSE`、`third_party/UPSTREAM.md` 和相关第三方声明。

## 参与贡献

欢迎 RoboMaster 战队和嵌入式开发者提交以下方向的改进：

- 更多目标芯片和 OpenOCD 目标脚本的实测报告。
- 多接收端同时烧录、采样和 UART 日志的性能数据。
- 跨平台网关和 VSIX 构建验证。
- 虚拟 COM、Agent MCP 和自动化测试脚本改进。
- 更紧凑的面板、侧栏体验和现场故障诊断信息。

提交问题时建议附上：

- KittyLink 固件、网关和插件版本。
- 发送端、接收端数量和槽位分配。
- 目标 MCU、OpenOCD 配置和操作步骤。
- 完整的错误信息、OpenOCD 日志和复现步骤。

## 结语

KittyLink 希望用可负担的硬件，把“一块无线 DAP 只能服务一台电脑”的限制变成可管理的
多槽共享调试资源。对于 RoboMaster 战队，它减少了探针拔插和电脑切换，让整车联调、分系统
调试、日志读取和 Agent 自动化可以在同一套无线链路上协作完成。
