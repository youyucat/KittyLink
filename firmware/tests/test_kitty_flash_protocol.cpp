#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "kitty_flash_protocol.hpp"
#include "stm32f4_flashloader_bin.hpp"

int main()
{
  using namespace KittyFlash;

  // 1. Frame length checks
  uint16_t len = 0;
  const uint8_t hello[] = {kCmd, static_cast<uint8_t>(Op::kHello)};
  assert(RequestLength(hello, sizeof(hello), len) && len == 2U);

  const uint8_t attach[] = {kCmd, static_cast<uint8_t>(Op::kAttachLoad), 0x10U, 0x27U, 12U};
  assert(RequestLength(attach, sizeof(attach), len) && len == 5U);

  const uint8_t erase[] = {kCmd, static_cast<uint8_t>(Op::kEraseMask), 0x05U, 0x00U};
  assert(RequestLength(erase, sizeof(erase), len) && len == 4U);

  std::vector<uint8_t> wr(11U + 16U, 0xABU);
  wr[0] = kCmd;
  wr[1] = static_cast<uint8_t>(Op::kWriteChunk);
  WriteLe16(wr.data() + 9U, 16U);
  assert(RequestLength(wr.data(), static_cast<uint16_t>(wr.size()), len) && len == 27U);

  // Oversized payload must be rejected
  WriteLe16(wr.data() + 9U, kMaxChunkPayload + 1U);
  assert(!RequestLength(wr.data(), 1024U, len));

  // 2. LZ4 decompression test (literals + overlapping RLE match: "ABCD" + repeat 12 bytes -> 16 bytes)
  // Token: lit=4 (0x40), match_len=12 -> 12-4=8 (0x08) => 0x48, "ABCD", offset=4 (0x04,0x00)
  const uint8_t lz4_in[] = {0x48U, 'A', 'B', 'C', 'D', 0x04U, 0x00U};
  uint8_t out_buf[32] = {};
  size_t out_len = 0U;
  assert(Lz4DecompressBlock(lz4_in, sizeof(lz4_in), out_buf, sizeof(out_buf), out_len));
  assert(out_len == 16U);
  assert(std::memcmp(out_buf, "ABCDABCDABCDABCD", 16U) == 0);

  // Corrupt offset=0 must fail cleanly
  const uint8_t bad_lz4[] = {0x40U, 'A', 'B', 'C', 'D', 0x00U, 0x00U};
  assert(!Lz4DecompressBlock(bad_lz4, sizeof(bad_lz4), out_buf, sizeof(out_buf), out_len));

  // 3. Flashloader binary sanity
  assert(sizeof(kStm32F4Loader) >= 128U && sizeof(kStm32F4Loader) <= 1024U);
  assert((sizeof(kStm32F4Loader) & 3U) == 0U);

  std::printf("PASS: kitty_flash_protocol + LZ4 + STM32F4 Flashloader (%zu bytes)\n",
              sizeof(kStm32F4Loader));
  return 0;
}
