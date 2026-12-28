// SPDX-License-Identifier: Apache-2.0
#pragma once

// XR-DAP 厂商命令 0x87：多客户端网关经发送端转发带槽位的 DAP 包。纯逻辑。
//
// XR-DAP vendor command 0x87: a multi-client gateway forwards slot-tagged DAP packets
// through the transmitter. Pure logic.

#include <cstdint>

namespace XrDap::Radio
{

inline constexpr uint8_t kHubCommand = 0x87U;
inline constexpr uint32_t kHubFeature = 1U << 8;
inline constexpr uint16_t kHubRequestOverhead = 5U;
inline constexpr uint16_t kHubReplyOverhead = 5U;
inline constexpr uint16_t kHubMaxDapPacket = 1024U - kHubRequestOverhead;

enum class HubOp : uint8_t
{
  kForward = 1,
  kClose = 2,
};

enum class HubStatus : uint8_t
{
  kOk = 0,
  kBadRequest = 1,
  kNotConfigured = 2,
  kRadioError = 3,
};

/// 解析一条 0x87 请求的完整长度。 / Parse the complete length of a 0x87 request.
inline bool HubRequestLength(const uint8_t* req, uint16_t avail, uint16_t& len)
{
  len = 0U;
  if (req == nullptr || avail < 3U || req[0] != kHubCommand)
  {
    return false;
  }
  if (req[1] == static_cast<uint8_t>(HubOp::kClose))
  {
    len = 3U;
    return true;
  }
  if (req[1] != static_cast<uint8_t>(HubOp::kForward) || avail < kHubRequestOverhead)
  {
    return false;
  }
  const uint16_t payload = static_cast<uint16_t>(req[3] | (static_cast<uint16_t>(req[4]) << 8));
  if (payload == 0U || payload > kHubMaxDapPacket ||
      static_cast<uint32_t>(avail) < static_cast<uint32_t>(kHubRequestOverhead) + payload)
  {
    return false;
  }
  len = static_cast<uint16_t>(kHubRequestOverhead + payload);
  return true;
}

}  // namespace XrDap::Radio
