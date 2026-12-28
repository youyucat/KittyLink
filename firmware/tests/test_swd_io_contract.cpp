// SPDX-License-Identifier: Apache-2.0
#include "swd_io_contract.hpp"
#include "test.hpp"

TEST(swd_split_io_direction_levels)
{
  using XrDap::SwdIoSemantics;

  constexpr uint32_t data = 0x02U;
  constexpr uint32_t direction = 0x04U;
  constexpr uint32_t clock = 0x01U;

  CHECK(SwdIoSemantics::DriveIdle(data, clock, false) == 0x02U);
  CHECK(SwdIoSemantics::DriveIdle(data, clock, true) == 0x03U);
  CHECK(SwdIoSemantics::ReleaseIdle(data, direction, clock, false) == 0x06U);
  CHECK(SwdIoSemantics::ReleaseIdle(data, direction, clock, true) == 0x07U);
}
