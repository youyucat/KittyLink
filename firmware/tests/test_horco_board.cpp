// SPDX-License-Identifier: Apache-2.0
#include "config.hpp"
#include "test.hpp"

TEST(horco_s3_pin_contract)
{
  using namespace XrDap::Config;

  CHECK(kSwclkGpio == 37);
  CHECK(kSwdioGpio == 47);
  CHECK(kSwdioInputGpio == 35);
  CHECK(kSwdioDirectionGpio == 36);
  CHECK(kNresetGpio == 40);
  CHECK(kTdiGpio == 39);
  CHECK(kTdoGpio == 38);
  CHECK(kTargetUartEnabled);
  CHECK(kTargetUartPort == 1);
  CHECK(kTargetUartTxGpio == 42);
  CHECK(kTargetUartRxGpio == 41);
  CHECK(!kSerialLink);
  CHECK(kStatusLedGpio == 48);
  CHECK(kWifiButtonGpio == 21);
  CHECK(kPairButtonGpio == 21);
  CHECK(kRadioMultiPeer);
}
