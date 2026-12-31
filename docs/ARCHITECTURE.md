# 架构

## 数据路径

```text
电脑 B/C EmberProbe
  -> 本机回环 CMSIS-DAP TCP 桥
  -> KittyLink TCP (KLY1 二进制帧)
  -> 电脑 A kittylink-gateway
  -> USB DAP 0x87 Hub 命令
  -> ESP32-S3 发送端 HubHost[slot]
  -> 多槽 RadioLink
  -> 接收端 RemoteLink
  -> SWD 目标
```

发送端为每个槽位保存独立的 `HostSession`、SWD 时钟、链路身份和会话号。关闭或超时一个
槽位只结束该槽位，不调用其他槽位的远端 `DAP_Disconnect`。

## 0x87 Hub 命令

请求：

```text
87 op slot len_lo len_hi dap_packet...
```

响应：

```text
87 status slot len_lo len_hi dap_reply...
```

- `op=1`：向槽位转发一条 CMSIS-DAP 包。
- `op=2`：释放该槽位远端会话，请求体固定为 3 字节。
- 状态：0 成功，1 请求错误，2 槽位未配置，3 射频或远端失败。
- 单条 DAP 包最大 1019 字节，使带 5 字节 Hub 头的 USB 包不超过 1024 字节。

`DAP_Info` 支持能力位 bit8。旧固件没有该位时，网关拒绝启动而不是让调试请求落到本机目标。

## 网关协议

TCP 帧格式：

```text
4 字节 "KLY1" + 1 字节 type + 4 字节 length_le + payload
```

- `0x01/0x81` HELLO：认证、返回持久令牌和槽位列表。
- `0x02/0x82` LEASE：取得接收端独占租约；带 `wait=true` 时，槽位被占用则进入 FIFO 等待队列。
- `0x03/0x83` RELEASE：释放租约并结束远端会话；排队中的客户端调用时用于取消排队。
- `0x04/0x84` SLOTS：查询槽位别名、在线、RSSI、忙碌状态和排队人数。
- `0x05/0x85` DAP：`[slot][dap...]` → `[status][reply...]`。
- `0x06/0x86` PING。
- `0x07/0x87` MANAGE：在电脑 A 上发起指定槽位配对、设置别名或清除槽位。

首次配对码只使用一次。持久令牌随机生成 32 字节，网关只在状态文件中保存 SHA-256。

槽位查询会先向发送端发送 `0x25` 无损在线扫描；只有已有调试会话导致扫描返回忙碌时，
才回退到固件缓存。每个槽位的探测窗口为 30 ms，并自动回退旧版 2 字节 PING，避免旧固件
接收端被误判离线。网关会按槽位分别发送单槽 `0x25`，每次探测后回到活动槽并等待射频
稳定，避免一次调用连续切换多个 peer。扫描被会话占用时，协议返回 `scan_verified=false`，
插件显示“状态未知”，不会把缓存状态冒充为在线或离线。

## 调度与并行

同一接收端同一时间只能有一个活动客户端租约，因此不同电脑不会同时改写同一个目标的
DAP/RTT 状态。其他电脑可以对同一槽位发送 `wait=true` 的 LEASE 请求并进入 FIFO 队列。
当前持有者主动 RELEASE 或 TCP 连接断开时，网关先结束该槽位远端会话，再允许队首在下一次
poll 时接管租约。不同接收端可以同时持有租约。

## 端到端 DAP 流水线

KittyLink 在完整链路上使用 4 深度窗口，而不是只在单段代码里改大缓冲：

1. EmberProbe 的 CMSIS-DAP TCP 桥在 `DAP_Info(0xFF)` 后附带 DAPP v1 offer，OpenOCD
   通过 `PacketCount` 确认窗口 4；包长先由 1024 钳制到 1019，但能力判断保留钳制前的值。
2. `KittyLinkConnection` 允许同一 KLY1 TCP 连接最多 4 条请求在途，并按发送顺序匹配响应。
3. 网关每条客户端连接使用独立读取和按序写回线程。连续同槽 DAP 请求有小聚合窗口，网关把
   同一批请求先全部写入 USB DAP 命令池，再按原顺序读取响应。
4. 发送端从能力位 bit10 宣告异步 Hub 支持。`HubHost::PollAsync` 为同一槽位维护 4 条无线
   流水线命令，支持应答重排、重传、超时和 USB 按序提交；换槽、Close、Disconnect 会等当前
   窗口清空后再执行，避免改变 SWD 会话语义。
5. 旧发送端没有 bit10 时，网关自动使用单包模式；新网关和新插件仍可兼容旧固件。

DAP 请求在同一槽位内严格 FIFO，以保证连接、寄存器操作、块传输和断开顺序不变。后台 UART
仍放在低优先级类，默认每连续处理 4 条前台上层任务后给 UART 一次有界机会；
`--interactive-burst` 可调整该比例。该流水线减少每包停等和跨层往返，但不会突破单套
ESP32-S3 射频/USB 的物理半双工上限。

ESP32-S3 只有一套 2.4 GHz 射频和一套发送端 SWD/USB 路径，所以“并行”是命令级公平分时，
不是多套物理硬件独立满速。
