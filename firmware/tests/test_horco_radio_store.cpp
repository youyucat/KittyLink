// SPDX-License-Identifier: Apache-2.0
#include <type_traits>

#include "radio_store.hpp"
#include "test.hpp"

TEST(horco_radio_store_contract)
{
  using XrDap::RadioStore;
  using XrDap::Radio::PeerStore;
  using XrDap::Radio::Store;

  static_assert(std::is_base_of_v<Store, RadioStore>);
  static_assert(std::is_base_of_v<PeerStore, RadioStore>);
  CHECK(true);
}
