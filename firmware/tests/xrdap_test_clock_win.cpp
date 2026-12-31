// SPDX-License-Identifier: Apache-2.0
#include "radio_fakes.hpp"
#include "timebase.hpp"

namespace LibXR
{
MicrosecondTimestamp Timebase::GetMicroseconds()
{
  return MicrosecondTimestamp(static_cast<uint64_t>(RadioTest::VirtualClock::Read()));
}

MillisecondTimestamp Timebase::GetMilliseconds()
{
  return MillisecondTimestamp(
      static_cast<uint32_t>(RadioTest::VirtualClock::Read() / 1000U));
}
}  // namespace LibXR
