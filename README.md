# KittyLink

KittyLink 是一套基于 Horco DAP_HS ESP32-S3 的“一主多从”USB / 局域网无线调试方案。
一台电脑通过 USB 独占一块发送端，最多 8 块接收端通过 2.4 GHz 私有链路连接目标板；
电脑 B、C 经局域网共享这台发送端，分别占用不同接收端槽位。不同用户操作不同目标时，
网关按 DAP 命令轮转，并对 RTT、寄存器、断点等交互命令优先，对 Flash 等批量传输限时让行。

## 已实现

- Horco DAP_HS 的真实引脚映射和分体式 SWDIO 方向控制：
  - SWCLK：GPIO37
  - SWDIO 输出：GPIO47
  - SWDIO 回读：GPIO35
  - SGM3157 方向控制：GPIO36，低电平输出、高电平回读
  - nRESET：GPIO40
  - TDI / TDO：GPIO39 / GPIO38
  - UART1 TX / RX：GPIO42 / GPIO41
  - WS2812：GPIO48
  - K-A / BOOT：GPIO0，K-B / 配对与清除：GPIO21
  - USB D- / D+：GPIO19 / GPIO20
- ESP-IDF 5.5.6 下的 Horco Radio 与 Wi-Fi 两个互斥备用镜像。
- `0x87` 多槽 Hub 转发命令：每个槽位保留独立的 `HostSession`、SWD 时钟和远端 DAP 状态。
- 无线 8 槽配对、别名、在线扫描、接收端按键配对与清除。
- 接收端配对完成后显示绿色就绪呼吸灯；每次槽位查询先用 `0x25` 无损扫描刷新在线状态，
  拔掉接收端后不会继续显示旧的在线状态和 RSSI。
- 在线探测使用 30 ms 窗口并在新版 `renew-only PING` 无响应时回退旧版 2 字节 PING，
  兼容旧固件接收端并降低多槽扫描漏检概率。
- 网关按槽位分别发送单槽 `0x25` 探测并留出射频切换稳定时间；调试会话占用导致无法扫描
  时显示“状态未知”，不把缓存状态误报为在线或离线。
- `xrdap-gateway`：独占发送端 USB，提供 TCP 二进制转发、一次性配对码、持久令牌、
  每槽独占租约、交互优先/批量防饿死调度。
- EmberProbe 适配：连接网关后在电脑 B、C 本地启动 CMSIS-DAP TCP 桥，现有 OpenOCD、
  烧录、GDB、RTT、变量采样、外设和 RTOS 功能继续复用。
- 目标串口：接收端 `0x88` 厂商命令按槽位访问本板 UART1（TX GPIO42 / RX GPIO41），
  网关 KLY1 `Uart` 帧支持参数配置、双向读写和关闭；发送端仍在 `0x87` Hub 中按槽位调度。
- 串口仲裁：同一槽位 DAP 正在烧录、调试、RTT 或采样时，UART 返回等待（`WAIT`）而不是
  抢占或打断；不同槽位可继续并行。网关把 UART 作为批量流参与公平队列，避免被交互命令饿死。
- 远程虚拟串口：电脑 B、C 的 EmberProbe 可一键配置 com0com 真实虚拟 COM；同时始终提供
  本机 `127.0.0.1` UART TCP 与 Agent MCP 工具（`uart_status/read/write/configure/close`），
  无驱动时也能实时读取目标日志。

## 目录

| 路径 | 内容 |
| --- | --- |
| `firmware/esp32sx` | Horco ESP32-S3 固件工程 |
| `firmware/common`, `firmware/tests` | 共有固件逻辑与宿主单元测试 |
| `third_party/xrdap-core` | 多槽 RadioLink、0x87 Hub、采样与厂商协议 |
| `third_party/libxr` | 固件依赖，包含 ESP-IDF 5.5.6 GDMA 枚举兼容修复 |
| `host/xrdap-gateway` | 电脑 A 的 USB→LAN 网关 |
| `host/xrdap` | 网关使用的 XR-DAP 主机库 |
| `firmware/bin` | 已编译的合并固件 |
| `host/bin` | Windows x64 网关可执行文件 |
| `scripts` | 固件和网关构建脚本 |
| `docs` | 硬件、架构、协议与烧录说明 |
| `docs/COMPATIBILITY.md` | EmberProbe 功能兼容性与未适配范围 |

## 工作方式

1. 每块 Horco 板烧写同一份 `xrdap-horco-s3-radio.bin`。连接电脑 USB 的板作为发送端，
   连接目标且未被 USB 主机占用的板作为接收端。
2. 发送端在电脑 A 上独占一块接收端槽位；电脑 B、C 不直接接触发送端 USB，而是连接
   `xrdap-gateway` 的 TCP 端口。
3. 不同接收端可由不同客户端同时持有租约。发送端一次只处理一条无线 DAP 命令，但会在
   客户端和槽位之间调度，因此交互延迟可测，两个客户端不会共享或清除彼此的 DAP 会话。
4. 单个槽位同一时间只有一个独占租约，第二个客户端会收到明确的 `busy` 错误。

“并行”是数据包/命令级分时，不是 ESP32-S3 上两套独立射频或两套独立 SWD 硬件同时满速。
单客户端独占全部可用链路带宽；多客户端共享总带宽。

## 快速开始

电脑 A：

```powershell
.\host\bin\xrdap-gateway.exe --listen 0.0.0.0:8765
```

网关会打印六位一次性配对码。用 USB 序列号在插有多块探针时明确指定发送端：

```powershell
.\host\bin\xrdap-gateway.exe --serial <发送端序列号> --listen 0.0.0.0:8765
```

需要固定、可重复使用的配对码时：

```powershell
.\host\bin\xrdap-gateway.exe --fixed-pair-code 123456 --listen 0.0.0.0:8765
```

`0.0.0.0` 是监听地址；电脑 B、C 必须填写电脑 A 的局域网 IP，例如
`192.168.10.49:8765`。EmberProbe 侧栏会直接显示可用的局域网网关地址。

接收端配对：接收端只需接目标板或独立供电，不需要接电脑 USB。未配置时短按目标接收端的
K-B（GPIO21）后松手，LED 快闪表示参与本次配对；已配置时按住 3 秒再松手重新配对，
按住 6 秒清除本机接收端身份。K-A / GPIO0 保留给 ESP32-S3 下载模式。

也可以在电脑 A 的 EmberProbe 中直接执行 `KittyLink: 添加接收端`：选择 A、B、C 对应的
槽位或下一个空槽，发送端会自动进入指定槽位的配对状态，随后在 10 秒内短按目标接收端的
K-B 即可。`KittyLink: 重命名接收端` 可设置 A/B/C 等别名，`KittyLink: 清除接收端配对`
可删除发送端保存的槽位记录。

EmberProbe 侧栏提供独立的“调试器配置”和 KittyLink 操作卡片；后者集中提供网关启停、
接收端列表、添加/重命名/清除、点击槽位直接连接、登录远程网关、固定配对码设置、
本机局域网网关地址和实时状态。

电脑 B、C 在已安装 KittyLink 适配的 EmberProbe 中执行：

1. `KittyLink: 连接接收端`
2. 输入电脑 A 的地址，例如 `192.168.1.20:8765`
3. 首次输入网关打印的六位配对码，之后使用工作区保存的持久令牌
4. 选择接收端槽位

随后按 EmberProbe 原有流程选择目标 MCU 并烧录、调试或采集 RTT/变量。

目标 UART / Agent 串口：

1. 电脑 B、C 连接 KittyLink 槽位后，侧栏“目标串口 / Agent COM”会显示状态。
2. 点击“安装/配置虚拟串口”会下载官方签名的 com0com 3.0.0.0，弹出一次 Windows UAC，
   创建一对虚拟 COM；Agent 使用面板显示的 COM 口，插件内部桥接另一端。
3. 未安装驱动时，面板仍会显示 `127.0.0.1:<端口>` Raw UART TCP 地址，Agent 可直接调用
   `uart_read/uart_write` MCP 工具。
4. 默认 115200 8N1；点击“配置串口”或调用 `uart_configure` 可改为其他波特率与校验参数。
   烧录/调试/RTT/采样期间串口自动进入“等待探针空闲”，不会打断当前操作。

## 构建

需要 ESP-IDF 5.5.6 和 Rust 1.85 或更新版本。

```powershell
.\scripts\build-all.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

只构建主机网关：

```powershell
cd host
cargo test -p xrdap-gateway
cargo build --release -p xrdap-gateway
```

## 验证边界

本仓库的自动测试已验证：

- 两个 ESP32-S3 固件镜像在 ESP-IDF 5.5.6 下完整编译、链接并生成合并镜像。
- SWD 分体引脚电气状态、多槽持久化、配对手势、Hub 两槽交错与独立会话。
- `xrdap-core` Windows 可运行的 211 个协议/无线电/厂商扩展用例。
- 网关认证、一次性配对码、持久令牌、独占租约、TCP 端到端转发和调度公平性。
- EmberProbe 的虚拟探针、OpenOCD CMSIS-DAP TCP 参数与本地桥测试。
- 网关 UART `WAIT` 门控、跨槽位独立 UART/DAP、`0x88` 请求长度与接收端路由单元测试。

真实硬件上的无线距离、板间吞吐、目标 Flash/GDB/RTT 和长时间稳定性仍需使用实物验收。
自动测试和交叉编译不能替代这一步。

## 许可证

Apache-2.0。第三方来源与本地修改见 `third_party/UPSTREAM.md`。
