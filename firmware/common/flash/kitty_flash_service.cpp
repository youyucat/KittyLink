// SPDX-License-Identifier: Apache-2.0
// KittyFlash (0x8A) 边缘极速烧录引擎实现（位于 Flash，零 IRAM 占用）。
#include "kitty_flash_service.hpp"

#ifdef ESP_PLATFORM

#include <cstring>

#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "stm32f4_flashloader_bin.hpp"

namespace KittyFlash
{
namespace
{
using Req = LibXR::Debug::SwdProtocol::Request;
using Resp = LibXR::Debug::SwdProtocol::Response;
using Ack = LibXR::Debug::SwdProtocol::Ack;

constexpr uint32_t kDhcsr = 0xE000EDF0U;
constexpr uint32_t kDcrsr = 0xE000EDF4U;
constexpr uint32_t kDcrdr = 0xE000EDF8U;
constexpr uint32_t kAircr = 0xE000ED0CU;

constexpr uint32_t kCtrlCmdOff = 0x00U;
constexpr uint32_t kCtrlStatusOff = 0x04U;
constexpr uint32_t kCtrlEraseOff = 0x08U;
constexpr uint32_t kCtrlProgAddrOff = 0x0CU;
constexpr uint32_t kCtrlProgSrcOff = 0x10U;
constexpr uint32_t kCtrlProgLenOff = 0x14U;
constexpr uint32_t kCtrlCrcOff = 0x18U;
constexpr uint32_t kCtrlSecCntOff = 0x1CU;
constexpr uint32_t kCtrlSecCrcOff = 0x20U;
}  // namespace

bool Service::HandleVendorCommand(void* ctx, const uint8_t* req, uint16_t len, uint8_t* resp,
                                  uint16_t cap, uint16_t& out)
{
  if (ctx == nullptr)
  {
    return false;
  }
  return static_cast<Service*>(ctx)->Handle(req, len, resp, cap, out);
}

bool Service::VendorRequestLength(const uint8_t* req, uint16_t avail, uint16_t& len)
{
  return RequestLength(req, avail, len);
}

bool Service::Handle(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap, uint16_t& out)
{
  if (len < 2U || req[0] != kCmd || cap < 8U)
  {
    return false;
  }
  resp[0] = kCmd;
  switch (static_cast<Op>(req[1]))
  {
    case Op::kHello:
      resp[1] = static_cast<uint8_t>(Status::kOk);
      resp[2] = kVersion;
      resp[3] = kCapAll;
      WriteLe16(resp + 4U, kMaxChunkPayload);
      WriteLe16(resp + 6U, static_cast<uint16_t>(kSlotSize));
      out = 8U;
      return true;
    case Op::kAttachLoad:
      return HandleAttachLoad(req, len, resp, cap, out);
    case Op::kEraseMask:
      return HandleEraseMask(req, len, resp, cap, out);
    case Op::kWriteChunk:
      return HandleWriteChunk(req, len, resp, cap, out);
    case Op::kFinishVerify:
      return HandleFinishVerify(req, len, resp, cap, out);
    default:
      resp[1] = static_cast<uint8_t>(Status::kBadArg);
      out = 2U;
      return true;
  }
}

bool Service::SwdXfer(bool ap, bool rnw, uint8_t addr, uint32_t wdata, uint32_t& rdata)
{
  Req r{};
  r.port = ap ? LibXR::Debug::SwdProtocol::Port::AP : LibXR::Debug::SwdProtocol::Port::DP;
  r.rnw = rnw;
  r.addr2b = static_cast<uint8_t>((addr >> 2U) & 0x03U);
  r.wdata = wdata;
  for (int retry = 0; retry < 64; ++retry)
  {
    Resp rp{};
    if (swd_.Transfer(r, rp) != LibXR::ErrorCode::OK)
    {
      return false;
    }
    if (rp.ack == Ack::OK)
    {
      rdata = rp.rdata;
      return true;
    }
    if (rp.ack != Ack::WAIT)
    {
      return false;
    }
  }
  return false;
}

bool Service::DpWrite(uint8_t addr, uint32_t val)
{
  uint32_t dummy = 0U;
  return SwdXfer(false, false, addr, val, dummy);
}

bool Service::DpRead(uint8_t addr, uint32_t& val) { return SwdXfer(false, true, addr, 0U, val); }

bool Service::ApWrite(uint8_t addr, uint32_t val)
{
  uint32_t dummy = 0U;
  return SwdXfer(true, false, addr, val, dummy);
}

bool Service::ApRead(uint8_t addr, uint32_t& val)
{
  uint32_t dummy = 0U;
  if (!SwdXfer(true, true, addr, 0U, dummy))
  {
    return false;
  }
  return DpRead(0x0CU, val);
}

bool Service::MemWrite32(uint32_t addr, uint32_t val)
{
  return ApWrite(0x04U, addr) && ApWrite(0x0CU, val);
}

bool Service::MemRead32(uint32_t addr, uint32_t& val)
{
  return ApWrite(0x04U, addr) && ApRead(0x0CU, val);
}

bool Service::FlushApWrites()
{
  // Reading DP RDBUFF waits for all posted AP writes to complete on the AHB bus, so
  // the Flashloader cannot observe the command word before the data it points at.
  uint32_t dummy = 0U;
  return DpRead(0x0CU, dummy);
}

bool Service::MemWriteBlock32(uint32_t addr, const uint8_t* data, uint32_t bytes)
{
  // CSW was programmed with AddrInc=1 (0x23000012) in AttachLoad, so the MEM-AP
  // auto-increments TAR after every DRW write and wraps inside the 1 KB page. Writing
  // TAR once per page and then streaming DRW words halves the number of SWD packets
  // per word compared with re-writing TAR for every word.
  uint32_t off = 0U;
  while (off < bytes)
  {
    const uint32_t cur_addr = addr + off;
    const uint32_t page_rem = 1024U - (cur_addr & 0x3FFU);
    uint32_t chunk = bytes - off;
    if (chunk > page_rem)
    {
      chunk = page_rem;
    }
    if (!ApWrite(0x04U, cur_addr))
    {
      return false;
    }
    for (uint32_t i = 0U; i < chunk; i += 4U)
    {
      if (!ApWrite(0x0CU, ReadLe32(data + off + i)))
      {
        return false;
      }
    }
    off += chunk;
  }
  return FlushApWrites();
}

bool Service::WriteCoreReg(uint32_t reg_idx, uint32_t val)
{
  if (!MemWrite32(kDcrdr, val) || !MemWrite32(kDcrsr, reg_idx | (1U << 16U)))
  {
    return false;
  }
  for (int i = 0; i < 64; ++i)
  {
    uint32_t dhcsr = 0U;
    if (!MemRead32(kDhcsr, dhcsr))
    {
      return false;
    }
    if ((dhcsr & (1U << 16U)) != 0U)
    {
      return true;
    }
  }
  return false;
}

bool Service::WaitLoaderIdle(uint32_t timeout_ms, uint32_t& status_out)
{
  const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000LL;
  while (esp_timer_get_time() < deadline)
  {
    uint32_t cmd = 1U;
    if (!MemRead32(kCtrlAddr + kCtrlCmdOff, cmd))
    {
      return false;
    }
    if (cmd == 0U)
    {
      return MemRead32(kCtrlAddr + kCtrlStatusOff, status_out);
    }
    // The loader can stay busy for tens of milliseconds (8 KB program = ~32 ms, sector
    // erase = ~1 s). Polling via SWD in a tight loop only burns core 1 and SWD cycles;
    // a short backoff keeps the bus quiet with negligible added completion latency.
    esp_rom_delay_us(50);
  }
  return false;
}

bool Service::HandleAttachLoad(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                               uint16_t& out)
{
  if (len < 5U)
  {
    resp[1] = static_cast<uint8_t>(Status::kBadArg);
    out = 2U;
    return true;
  }
  const uint16_t swd_khz = ReadLe16(req + 2U);
  const uint8_t sec_cnt = req[4];
  if (sec_cnt == 0U || sec_cnt > 12U || cap < static_cast<uint16_t>(7U + sec_cnt * 4U))
  {
    resp[1] = static_cast<uint8_t>(Status::kBadArg);
    out = 2U;
    return true;
  }

  const uint32_t hz = (swd_khz >= 100U && swd_khz <= 20000U)
                          ? static_cast<uint32_t>(swd_khz) * 1000U
                          : 10000000U;
  (void)swd_.SetClockHz(hz);
  if (swd_.EnterSwd() != LibXR::ErrorCode::OK)
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  uint32_t idcode = 0U;
  if (!DpRead(0x00U, idcode) || !DpWrite(0x00U, 0x1EU) || !DpWrite(0x08U, 0x00000000U) ||
      !DpWrite(0x04U, 0x50000000U))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  bool powered = false;
  for (int i = 0; i < 64; ++i)
  {
    uint32_t stat = 0U;
    if (DpRead(0x04U, stat) && (stat & 0xA0000000U) == 0xA0000000U)
    {
      powered = true;
      break;
    }
  }
  if (!powered || !ApWrite(0x00U, 0x23000012U) || !MemWrite32(kDhcsr, 0xA05F0003U))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  uint8_t zero_ctrl[0x50] = {};
  if (!MemWriteBlock32(kCtrlAddr, zero_ctrl, sizeof(zero_ctrl)) ||
      !MemWriteBlock32(kCodeAddr, kStm32F4Loader, sizeof(kStm32F4Loader)) ||
      !WriteCoreReg(13U, kStackTop) || !WriteCoreReg(15U, kCodeAddr) ||
      !WriteCoreReg(16U, 0x01000000U) || !MemWrite32(kDhcsr, 0xA05F0001U))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  uint32_t fl_status = 0U;
  if (!MemWrite32(kCtrlAddr + kCtrlSecCntOff, sec_cnt) ||
      !MemWrite32(kCtrlAddr + kCtrlCmdOff, 1U) || !WaitLoaderIdle(2000U, fl_status))
  {
    resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
    out = 2U;
    return true;
  }

  resp[1] = static_cast<uint8_t>(Status::kOk);
  WriteLe32(resp + 2U, idcode);
  resp[6] = sec_cnt;
  for (uint8_t s = 0U; s < sec_cnt; ++s)
  {
    uint32_t crc = 0U;
    if (!MemRead32(kCtrlAddr + kCtrlSecCrcOff + static_cast<uint32_t>(s) * 4U, crc))
    {
      resp[1] = static_cast<uint8_t>(Status::kSwdFail);
      out = 2U;
      return true;
    }
    WriteLe32(resp + 7U + static_cast<uint16_t>(s) * 4U, crc);
  }

  if (decomp_buf_ == nullptr)
  {
    decomp_buf_ = static_cast<uint8_t*>(
        heap_caps_malloc(kMaxRawChunk, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (decomp_buf_ == nullptr)
    {
      resp[1] = static_cast<uint8_t>(Status::kLz4Err);
      out = 2U;
      return true;
    }
  }

  attached_ = true;
  active_slot_ = 0U;
  pending_prog_ = false;
  out = static_cast<uint16_t>(7U + sec_cnt * 4U);
  return true;
}

bool Service::HandleEraseMask(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                              uint16_t& out)
{
  if (!attached_ || len < 4U || cap < 6U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  const uint16_t mask = ReadLe16(req + 2U);
  uint32_t fl_status = 0U;
  if (mask != 0U)
  {
    if (!MemWrite32(kCtrlAddr + kCtrlEraseOff, mask) ||
        !MemWrite32(kCtrlAddr + kCtrlCmdOff, 2U) || !WaitLoaderIdle(25000U, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      out = 2U;
      return true;
    }
  }
  resp[1] = static_cast<uint8_t>(fl_status == 0U ? Status::kOk : Status::kFlashErr);
  WriteLe32(resp + 2U, fl_status);
  out = 6U;
  return true;
}

bool Service::HandleWriteChunk(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                               uint16_t& out)
{
  if (!attached_ || len < 11U || cap < 6U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  const uint32_t dst_addr = ReadLe32(req + 2U);
  const uint8_t flags = req[6];
  const uint16_t raw_len = ReadLe16(req + 7U);
  const uint16_t pay_len = ReadLe16(req + 9U);
  if (raw_len == 0U || (raw_len & 3U) != 0U || raw_len > kMaxRawChunk ||
      static_cast<uint16_t>(11U + pay_len) != len)
  {
    resp[1] = static_cast<uint8_t>(Status::kBadArg);
    out = 2U;
    return true;
  }

  const uint8_t* raw_ptr = req + 11U;
  if ((flags & kWriteFlagLz4) != 0U)
  {
    size_t dec_len = 0U;
    if (decomp_buf_ == nullptr ||
        !Lz4DecompressBlock(req + 11U, pay_len, decomp_buf_, kMaxRawChunk, dec_len) ||
        dec_len != raw_len)
    {
      resp[1] = static_cast<uint8_t>(Status::kLz4Err);
      out = 2U;
      return true;
    }
    raw_ptr = decomp_buf_;
  }
  else if (pay_len != raw_len)
  {
    resp[1] = static_cast<uint8_t>(Status::kBadArg);
    out = 2U;
    return true;
  }

  const uint32_t slot_addr = (active_slot_ == 0U) ? kPingAddr : kPongAddr;
  if (!MemWriteBlock32(slot_addr, raw_ptr, raw_len))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  uint32_t fl_status = 0U;
  if (pending_prog_)
  {
    if (!WaitLoaderIdle(3000U, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      out = 2U;
      return true;
    }
    if (fl_status != 0U)
    {
      pending_prog_ = false;
      resp[1] = static_cast<uint8_t>(Status::kFlashErr);
      WriteLe32(resp + 2U, fl_status);
      out = 6U;
      return true;
    }
  }

  if ((flags & kWriteFlagResetCrc) != 0U)
  {
    if (!MemWrite32(kCtrlAddr + kCtrlCmdOff, 4U) || !WaitLoaderIdle(500U, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      out = 2U;
      return true;
    }
  }

  // prog_addr/prog_src/prog_len are contiguous in the control block: write them as one
  // auto-incrementing block instead of three separate TAR+DRW pairs.
  uint8_t prog_args[12];
  WriteLe32(prog_args + 0U, dst_addr);
  WriteLe32(prog_args + 4U, slot_addr);
  WriteLe32(prog_args + 8U, raw_len);
  if (!MemWriteBlock32(kCtrlAddr + kCtrlProgAddrOff, prog_args, sizeof(prog_args)) ||
      !MemWrite32(kCtrlAddr + kCtrlCmdOff, 3U) || !FlushApWrites())
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  active_slot_ ^= 1U;
  pending_prog_ = true;
  resp[1] = static_cast<uint8_t>(Status::kOk);
  WriteLe32(resp + 2U, 0U);
  out = 6U;
  return true;
}

bool Service::HandleFinishVerify(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                                 uint16_t& out)
{
  if (!attached_ || len < 3U || cap < 10U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  uint32_t fl_status = 0U;
  if (pending_prog_)
  {
    if (!WaitLoaderIdle(3000U, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      out = 2U;
      return true;
    }
    pending_prog_ = false;
  }
  uint32_t crc32 = 0U;
  if (!MemRead32(kCtrlAddr + kCtrlCrcOff, crc32))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  if (req[2] != 0U)
  {
    (void)MemWrite32(kDhcsr, 0xA05F0000U);
    (void)MemWrite32(kAircr, 0x05FA0004U);
  }
  attached_ = false;
  if (decomp_buf_ != nullptr)
  {
    heap_caps_free(decomp_buf_);
    decomp_buf_ = nullptr;
  }
  resp[1] = static_cast<uint8_t>(fl_status == 0U ? Status::kOk : Status::kFlashErr);
  WriteLe32(resp + 2U, crc32);
  WriteLe32(resp + 6U, fl_status);
  out = 10U;
  return true;
}

}  // namespace KittyFlash

#endif  // ESP_PLATFORM
