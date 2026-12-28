// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

namespace XrDap
{

/// Horco-S3 SGM3157 电气语义：Select 低电平接通 GPIO47 输出支路，高电平接通 GPIO35
/// 输入支路。直接双向 GPIO 的方向脚掩码为 0，因此两个结果都只保留数据脚空闲电平。
///
/// Horco-S3 SGM3157 electrical semantics: Select low connects the GPIO47 output branch
/// and high connects the GPIO35 input branch. A direct bidirectional GPIO has a zero
/// direction mask, so both results keep only the data-pin idle level.
struct SwdIoSemantics
{
  static constexpr uint32_t DriveIdle(uint32_t data_mask, uint32_t clock_mask,
                                      bool clock_high)
  {
    return data_mask | (clock_high ? clock_mask : 0U);
  }

  static constexpr uint32_t ReleaseIdle(uint32_t data_mask, uint32_t direction_mask,
                                        uint32_t clock_mask, bool clock_high)
  {
    return data_mask | direction_mask | (clock_high ? clock_mask : 0U);
  }
};

}  // namespace XrDap
