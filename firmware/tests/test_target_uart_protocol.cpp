// SPDX-License-Identifier: Apache-2.0
#include <cstdint>

#include "target_uart_protocol.hpp"
#include "test.hpp"

#define CHECK_EQ(a, b) CHECK((a) == (b))

namespace
{
using namespace XrDap;

TEST(target_uart_protocol_lengths_and_limits)
{
  uint16_t len = 0U;
  const uint8_t hello[] = {0x88U, 0x00U};
  CHECK(TargetUartProtocol::RequestLength(hello, sizeof(hello), len));
  CHECK_EQ(len, 2U);

  const uint8_t cfg[] = {0x88U, 0x01U, 0x00U, 0xC2U, 0x01U, 0x00U, 8U, 0U, 0U};
  CHECK(TargetUartProtocol::RequestLength(cfg, sizeof(cfg), len));
  CHECK_EQ(len, TargetUartProtocol::kConfigRequestSize);

  uint8_t ex[8] = {0x88U, 0x02U, 2U, 0U, 4U, 0U, 'O', 'K'};
  CHECK(TargetUartProtocol::RequestLength(ex, sizeof(ex), len));
  CHECK_EQ(len, 8U);
  CHECK(!TargetUartProtocol::RequestLength(ex, sizeof(ex) - 1U, len));

  // More than kMaxChunk rejected.
  uint8_t bad[6] = {0x88U, 0x02U, 0x01U, 0x03U, 0U, 0U};  // 769
  CHECK(!TargetUartProtocol::RequestLength(bad, sizeof(bad), len));

  const uint8_t close[] = {0x88U, 0x03U};
  CHECK(TargetUartProtocol::RequestLength(close, sizeof(close), len));
  CHECK_EQ(len, 2U);
  CHECK(!TargetUartProtocol::RequestLength(hello, 1U, len));
}

}  // namespace
