# EmberProbe 功能兼容性审计

## 结论

KittyLink 当前完整打通的是 **OpenOCD 虚拟 CMSIS-DAP TCP 路径**，不是 EmberProbe 所有后端和全部专有能力。

## 已适配

以下功能在硬件后端选择 `OpenOCD`、电脑 B/C 已完成
`KittyLink: 连接接收端` 后，通过同一个本地 CMSIS-DAP TCP 桥转发到电脑 A 的发送端：

- 标准单镜像 ELF / HEX / BIN 烧录和校验。
- F5 启动调试、Attach、断点、单步和内存读写。
- OpenOCD 多核调试配置。
- OpenOCD RTT 通道、终端输入和控制块扫描。
- OpenOCD Tcl-RPC 实时变量采样、变量写入、外设寄存器和数据断点。
- OpenOCD RTOS 任务、栈和线程上下文。
- 芯片信息读取、目标控制和故障信息读取。
- EmberProbe Agent 通过同一 OpenOCD 后端执行受确认保护的烧录与访问。
- A/B/C 等不同电脑占用不同接收端槽位；同一槽位保持独占活动租约，并支持 FIFO 排队和主动让出后的自动交接。
- 目标 UART / 日志：0x88 按槽位读写接收端 UART1，网关 KLY1 UART 帧与插件
  `uart_status/read/write/configure/close` MCP 工具共用同一通道。
- 远程虚拟 COM：Windows 下可安装官方签名 com0com 3.0.0.0，生成真实 COM 端口对；
  VOFA、外部串口工具和 Agent 打开面板显示的外部 COM 口，插件内部使用另一端桥接口；
  无驱动时仍可使用本地 Raw UART TCP 与 MCP 工具。
- 串口与烧录/调试/RTT/采样仲裁：同一槽位有 DAP 活动时串口返回 WAIT 并退避，
  不抢占、不打断；不同槽位互不阻塞。
- 端到端 4 深度 DAP 流水线：OpenOCD DAPP v1、EmberProbe KLY1 连接、网关同槽 USB
  批处理和发送端异步 `0x87` Hub 队列贯通；发送端能力位 bit10 缺失时自动退回单包。

## 有限制或尚未适配

- `probe-rs` 后端不能使用 KittyLink 虚拟探针；必须切换到 `OpenOCD`。
- `Near-DAP` 是另一套独立后端，不复用 KittyLink 的虚拟探针。
- XR-DAP 原生 overlay 不会自动把 KittyLink 识别成原生 XR-DAP 端点，因此固件的
  `0x80` 原生高速采样、变量访问和原生 RTT 不会自动启用；当前通常回退到 OpenOCD
  Tcl/RTT 路径。
- 物理 USB 探针清单和“自动检测探针”不会把 KittyLink 显示成一块 USB 调试器。
  已建立 KittyLink 连接后，操作通过虚拟探针提供器绕过物理 USB 清单。
- Bootloader / 多镜像部署已使用 KittyLink 的 TCP profile + endpoint 身份绑定；
  仍需在实板完成一次最终验收。
- 虚拟 COM 首次安装会下载签名驱动并弹出 Windows UAC；这是 Windows 对内核串口驱动的
  系统要求，插件无法绕过。
- Wi-Fi 备用镜像和 `0x86` Wi-Fi 配置、RadioLink 外部配置及角色/信道等底层专有设置，
  未全部放入 KittyLink 侧栏。
- 真实目标板上的无线 Flash、GDB、RTT、吞吐和长时间稳定性仍需实物验收。

## 常见报错

`OpenOCD 无法连接 KittyLink 本地 CMSIS-DAP TCP 桥` 表示 OpenOCD 没有连上电脑 B/C
本机的回环桥，不是电脑 B/C 的 USB 探针问题。处理顺序：

1. 确认当前 VS Code 窗口仍显示 KittyLink 已连接。
2. 重新执行 `KittyLink: 连接接收端`。
3. 保持电脑 A 网关和发送端 USB 在线，立即重试烧录或调试。
4. 确认 EmberProbe 硬件后端是 `OpenOCD`，没有使用外部未打 CMSIS-DAP TCP 补丁的
   OpenOCD。
