// SPDX-License-Identifier: Apache-2.0
#include <cstring>

#include "kitty_flash_protocol.hpp"
#include "stm32f4_flashloader_bin.hpp"
#include "test.hpp"

TEST(kitty_flash_protocol_framing)
{
  using namespace KittyFlash;

  // 1. Frame length checks
  uint16_t len = 0;
  const uint8_t hello[] = {kCmd, static_cast<uint8_t>(Op::kHello)};
  CHECK(RequestLength(hello, sizeof(hello), len) && len == 2U);

  const uint8_t attach[] = {kCmd, static_cast<uint8_t>(Op::kAttachLoad), 0x10U, 0x27U, 12U};
  CHECK(RequestLength(attach, sizeof(attach), len) && len == 5U);

  const uint8_t erase[] = {kCmd, static_cast<uint8_t>(Op::kEraseMask), 0x05U, 0x00U};
  CHECK(RequestLength(erase, sizeof(erase), len) && len == 4U);

  const uint8_t erase32[] = {
      kCmd, static_cast<uint8_t>(Op::kEraseMask32), 0x05U, 0x00U, 0x01U, 0x00U, kEraseFlagAsync};
  CHECK(RequestLength(erase32, sizeof(erase32), len) && len == 7U);
  CHECK(!RequestLength(erase32, 6U, len));

  const uint8_t poll[] = {kCmd, static_cast<uint8_t>(Op::kPollStatus)};
  CHECK(RequestLength(poll, sizeof(poll), len) && len == 2U);

  std::vector<uint8_t> wr(11U + 16U, 0xABU);
  wr[0] = kCmd;
  wr[1] = static_cast<uint8_t>(Op::kWriteChunk);
  WriteLe16(wr.data() + 9U, 16U);
  CHECK(RequestLength(wr.data(), static_cast<uint16_t>(wr.size()), len) && len == 27U);

  // Oversized payload must be rejected
  WriteLe16(wr.data() + 9U, kMaxChunkPayload + 1U);
  CHECK(!RequestLength(wr.data(), 1024U, len));
}

TEST(kitty_flash_lz4_block)
{
  using namespace KittyFlash;

  // 2. LZ4 decompression test (literals + overlapping RLE match: "ABCD" + repeat 12 bytes -> 16 bytes)
  // Token: lit=4 (0x40), match_len=12 -> 12-4=8 (0x08) => 0x48, "ABCD", offset=4 (0x04,0x00)
  const uint8_t lz4_in[] = {0x48U, 'A', 'B', 'C', 'D', 0x04U, 0x00U};
  uint8_t out_buf[32] = {};
  size_t out_len = 0U;
  CHECK(Lz4DecompressBlock(lz4_in, sizeof(lz4_in), out_buf, sizeof(out_buf), out_len));
  CHECK(out_len == 16U);
  CHECK(std::memcmp(out_buf, "ABCDABCDABCDABCD", 16U) == 0);

  // Corrupt offset=0 must fail cleanly
  const uint8_t bad_lz4[] = {0x40U, 'A', 'B', 'C', 'D', 0x00U, 0x00U};
  CHECK(!Lz4DecompressBlock(bad_lz4, sizeof(bad_lz4), out_buf, sizeof(out_buf), out_len));
}

TEST(kitty_flash_flashloader_image_layout)
{
  using namespace KittyFlash;

  // 3. Flashloader binary sanity: entry must sit at kCodeAddr (the service starts the
  //    core at kCodeAddr, so anything else would execute a helper or literal data
  //    first) and fit in the 0x20000080..0x200007FF code window above the 128-byte
  //    dual-bank control block and below the 2 KB stack at 0x20000800..0x20000FFF.
  CHECK(sizeof(kStm32F4Loader) >= 128U && sizeof(kStm32F4Loader) <= 1024U);
  CHECK((sizeof(kStm32F4Loader) & 3U) == 0U);
  CHECK(kCodeAddr == 0x20000080U);
  CHECK(kCodeAddr >= kCtrlAddr + 0x80U);
  CHECK(kCodeAddr + sizeof(kStm32F4Loader) <= kStackTop - 2048U);
  // First instruction must be real Thumb code, not zero padding.
  CHECK(kStm32F4Loader[0] != 0U || kStm32F4Loader[1] != 0U);
}
