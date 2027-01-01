// SPDX-License-Identifier: Apache-2.0
// 0x8A KittyFlash 原生边缘极速烧录协议（经 0x87 Hub 4 深度流水线透传至接收端 ESP32-S3）。
//
// 请求格式（单包 <= 1019 B，与 0x87 Hub 上限兼容）：
//   0x8A 0x00                                              HELLO：查能力
//   0x8A 0x01 swd_khz:u16 sector_count:u8                  ATTACH_LOAD：连SWD+灌Flashloader+扫<=24扇区硬件CRC32
//   0x8A 0x02 erase_mask:u16                               ERASE_MASK：同步擦除前12扇区（向后兼容）
//   0x8A 0x03 addr:u32 flags:u8 raw_len:u16 pay_len:u16 payload...
//                                                          WRITE_CHUNK：写入一块（flags bit0=LZ4压缩；S3解压+PingPong流水线写）
//   0x8A 0x04 reset_run:u8                                 FINISH_VERIFY：等末块完成+读4B硬件CRC32+可选复位运行
//   0x8A 0x05 erase_mask:u32 flags:u8                      ERASE_MASK32：24扇区双Bank擦除（flags bit0=异步，配合0x06轮询）
//   0x8A 0x06                                              POLL_STATUS：非阻塞查询loader是否仍在擦/写（避免超过RadioLink 1s预算）
//
// 响应格式：
//   hello:   [0x8A, status, ver, flags, max_payload:u16, slot_size:u16]
//   attach:  [0x8A, status, idcode:u32, sector_count:u8, sector_crc[sector_count]:u32...]
//   erase:   [0x8A, status, flash_sr:u32]
//   write:   [0x8A, status, flash_sr:u32]
//   finish:  [0x8A, status, crc32:u32, flash_sr:u32]
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace KittyFlash
{

inline constexpr uint8_t kCmd = 0x8AU;
inline constexpr uint8_t kVersion = 1U;
inline constexpr uint32_t kFeature = 0x0800U;  // bit11: KittyFlash native 0x8A
inline constexpr uint8_t kCapLz4 = 0x01U;
inline constexpr uint8_t kCapHwCrc = 0x02U;
inline constexpr uint8_t kCapPingPong = 0x04U;
inline constexpr uint8_t kCapDualBank = 0x08U;
inline constexpr uint8_t kCapAsyncErase = 0x10U;
inline constexpr uint8_t kCapAll =
    kCapLz4 | kCapHwCrc | kCapPingPong | kCapDualBank | kCapAsyncErase;

inline constexpr uint8_t kMaxSectors = 24U;         // STM32F427 2 MB Dual Bank (12 + 12)
inline constexpr uint16_t kMaxChunkPayload = 960U;  // 11B hdr + 960B <= 1019B Hub limit
inline constexpr uint16_t kMaxRawChunk = 8192U;     // Matches STM32F4 Ping/Pong slot size

enum class Op : uint8_t
{
  kHello = 0x00U,
  kAttachLoad = 0x01U,
  kEraseMask = 0x02U,
  kWriteChunk = 0x03U,
  kFinishVerify = 0x04U,
  kEraseMask32 = 0x05U,
  kPollStatus = 0x06U,
};

enum class Status : uint8_t
{
  kOk = 0x00U,
  kBadArg = 0x01U,
  kSwdFail = 0x02U,
  kLoaderTimeout = 0x03U,
  kFlashErr = 0x04U,
  kLz4Err = 0x05U,
  kNotAttached = 0x06U,
};

inline constexpr uint8_t kWriteFlagLz4 = 0x01U;
inline constexpr uint8_t kWriteFlagResetCrc = 0x02U;
inline constexpr uint8_t kEraseFlagAsync = 0x01U;

inline uint16_t ReadLe16(const uint8_t* p)
{
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8U);
}

inline uint32_t ReadLe32(const uint8_t* p)
{
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
         (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
}

inline void WriteLe16(uint8_t* p, uint16_t v)
{
  p[0] = static_cast<uint8_t>(v & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
}

inline void WriteLe32(uint8_t* p, uint32_t v)
{
  p[0] = static_cast<uint8_t>(v & 0xFFU);
  p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
  p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
  p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

inline bool RequestLength(const uint8_t* req, uint16_t avail, uint16_t& len)
{
  if (avail < 2U || req[0] != kCmd)
  {
    return false;
  }
  switch (static_cast<Op>(req[1]))
  {
    case Op::kHello:
      len = 2U;
      return true;
    case Op::kAttachLoad:
      if (avail < 5U)
      {
        return false;
      }
      len = 5U;
      return true;
    case Op::kEraseMask:
      if (avail < 4U)
      {
        return false;
      }
      len = 4U;
      return true;
    case Op::kWriteChunk:
    {
      if (avail < 11U)
      {
        return false;
      }
      const uint16_t pay_len = ReadLe16(req + 9U);
      if (pay_len > kMaxChunkPayload)
      {
        return false;
      }
      const uint16_t total = static_cast<uint16_t>(11U + pay_len);
      if (avail < total)
      {
        return false;
      }
      len = total;
      return true;
    }
    case Op::kFinishVerify:
      if (avail < 3U)
      {
        return false;
      }
      len = 3U;
      return true;
    case Op::kEraseMask32:
      if (avail < 7U)
      {
        return false;
      }
      len = 7U;
      return true;
    case Op::kPollStatus:
      len = 2U;
      return true;
    default:
      return false;
  }
}

/// 零依赖标准 LZ4 块解压器（严格边界检查，支持重叠拷贝）
inline bool Lz4DecompressBlock(const uint8_t* src, size_t src_len, uint8_t* dst, size_t dst_cap,
                               size_t& out_len)
{
  size_t ip = 0U;
  size_t op = 0U;

  while (ip < src_len)
  {
    const uint8_t token = src[ip++];
    size_t lit_len = static_cast<size_t>(token >> 4U);
    if (lit_len == 15U)
    {
      uint8_t s = 0U;
      do
      {
        if (ip >= src_len)
        {
          return false;
        }
        s = src[ip++];
        lit_len += s;
      } while (s == 255U);
    }

    if (ip + lit_len > src_len || op + lit_len > dst_cap)
    {
      return false;
    }
    if (lit_len > 0U)
    {
      std::memcpy(dst + op, src + ip, lit_len);
      ip += lit_len;
      op += lit_len;
    }

    if (ip >= src_len)
    {
      break;  // Last sequence ends after literals
    }

    if (ip + 2U > src_len)
    {
      return false;
    }
    const size_t offset = static_cast<size_t>(src[ip]) | (static_cast<size_t>(src[ip + 1U]) << 8U);
    ip += 2U;
    if (offset == 0U || offset > op)
    {
      return false;
    }

    size_t match_len = static_cast<size_t>(token & 0x0FU) + 4U;
    if ((token & 0x0FU) == 15U)
    {
      uint8_t s = 0U;
      do
      {
        if (ip >= src_len)
        {
          return false;
        }
        s = src[ip++];
        match_len += s;
      } while (s == 255U);
    }

    if (op + match_len > dst_cap)
    {
      return false;
    }
    size_t match_pos = op - offset;
    for (size_t i = 0U; i < match_len; ++i)
    {
      dst[op++] = dst[match_pos++];
    }
  }

  out_len = op;
  return true;
}

}  // namespace KittyFlash
