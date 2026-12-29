// SPDX-License-Identifier: Apache-2.0
#pragma once

// 0x88 厂商命令：经 KittyLink Hub 按槽位访问接收端本板目标 UART。
//
// 命令布局（多字节均为小端）：
//   0x88 0x00                                       查询能力
//   0x88 0x01 baud:u32 data:u8 parity:u8 stop:u8    设置串口参数并激活 Hub 串口
//   0x88 0x02 tx_len:u16 rx_cap:u16 tx_bytes...     一次非阻塞双向交换
//   0x88 0x03                                       关闭 Hub 串口通道
//
// 应答：
//   hello:    [0x88, status, version, max_chunk:u16, baud:u32, flags]
//   config:   [0x88, status, applied_baud:u32, flags]
//   exchange: [0x88, status, tx_accepted:u16, rx_len:u16, rx_bytes...]
//   close:    [0x88, status]
//
// Vendor command 0x88 for per-slot target UART access through the KittyLink Hub.

#include <cstdint>

namespace XrDap::TargetUartProtocol
{

inline constexpr uint8_t kCmd = 0x88U;
inline constexpr uint32_t kFeature = 1U << 9;
inline constexpr uint8_t kVersion = 1U;
inline constexpr uint16_t kMaxChunk = 768U;
inline constexpr uint16_t kRequestHeader = 6U;
inline constexpr uint16_t kReplyHeader = 6U;
inline constexpr uint16_t kConfigRequestSize = 9U;
inline constexpr uint16_t kHelloReplySize = 10U;
inline constexpr uint16_t kConfigReplySize = 7U;
inline constexpr uint16_t kExchangeReplyHeader = 6U;

enum class Op : uint8_t
{
  kHello = 0,
  kConfig = 1,
  kExchange = 2,
  kClose = 3,
};

inline uint16_t Get16(const uint8_t* p)
{
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8U));
}

inline uint32_t Get32(const uint8_t* p)
{
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
         (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

inline void Put16(uint8_t* p, uint16_t value)
{
  p[0] = static_cast<uint8_t>(value);
  p[1] = static_cast<uint8_t>(value >> 8U);
}

inline void Put32(uint8_t* p, uint32_t value)
{
  p[0] = static_cast<uint8_t>(value);
  p[1] = static_cast<uint8_t>(value >> 8U);
  p[2] = static_cast<uint8_t>(value >> 16U);
  p[3] = static_cast<uint8_t>(value >> 24U);
}

inline bool RequestLength(const uint8_t* req, uint16_t avail, uint16_t& len)
{
  len = 0U;
  if (req == nullptr || avail < 2U || req[0] != kCmd)
  {
    return false;
  }
  switch (static_cast<Op>(req[1]))
  {
    case Op::kHello:
      len = 2U;
      return true;
    case Op::kConfig:
      len = kConfigRequestSize;
      return avail >= len;
    case Op::kClose:
      len = 2U;
      return true;
    case Op::kExchange:
      if (avail < kRequestHeader)
      {
        return false;
      }
      {
        const uint16_t tx_len = Get16(req + 2);
        const uint16_t rx_cap = Get16(req + 4);
        if (tx_len > kMaxChunk || rx_cap > kMaxChunk)
        {
          return false;
        }
        len = static_cast<uint16_t>(kRequestHeader + tx_len);
        return avail >= len;
      }
  }
  return false;
}

}  // namespace XrDap::TargetUartProtocol
