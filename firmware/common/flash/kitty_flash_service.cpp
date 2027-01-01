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
constexpr uint32_t kDemcr = 0xE000EDFCU;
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
    {
      const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
      uint16_t raw_limit = 0U;
      if (largest >= 10240U)
      {
        raw_limit = 8192U;
      }
      else if (largest >= 5120U)
      {
        raw_limit = 4096U;
      }
      else if (largest >= 2560U)
      {
        raw_limit = 2048U;
      }
      uint8_t caps = kCapAll;
      if (raw_limit == 0U)
      {
        caps = static_cast<uint8_t>(caps & ~kCapLz4);
        raw_limit = kMaxChunkPayload;
      }
      resp[1] = static_cast<uint8_t>(Status::kOk);
      resp[2] = kVersion;
      resp[3] = caps;
      WriteLe16(resp + 4U, kMaxChunkPayload);
      WriteLe16(resp + 6U, raw_limit);
      out = 8U;
      return true;
    }
    case Op::kAttachLoad:
      return HandleAttachLoad(req, len, resp, cap, out);
    case Op::kEraseMask:
      return HandleEraseMask(req, len, resp, cap, out);
    case Op::kEraseMask32:
      return HandleEraseMask32(req, len, resp, cap, out);
    case Op::kPollStatus:
      return HandlePollStatus(req, len, resp, cap, out);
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
  int swd_errs = 0;
  while (esp_timer_get_time() < deadline)
  {
    uint32_t cmd = 1U;
    if (!MemRead32(kCtrlAddr + kCtrlCmdOff, cmd))
    {
      if (++swd_errs >= 8)
      {
        status_out = 0xDEAD0000U;
        return false;
      }
      (void)DpWrite(0x00U, 0x1EU);  // Clear STICKYERR/WDATAERR and retry
      esp_rom_delay_us(200);
      continue;
    }
    swd_errs = 0;
    if (cmd == 0U)
    {
      return MemRead32(kCtrlAddr + kCtrlStatusOff, status_out);
    }
    status_out = cmd;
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
  if (sec_cnt == 0U || sec_cnt > kMaxSectors || cap < static_cast<uint16_t>(7U + sec_cnt * 4U))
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

  // Clean reset-halt via DEMCR.VC_CORERESET + AIRCR.SYSRESETREQ so running FreeRTOS/DMA/TIM/CAN
  // peripherals and NVIC interrupts are reset cleanly before we overwrite SRAM and run the loader.
  // Flush DEMCR first, clear sticky DHCSR.S_RESET_ST, then wait >=2 ms after SYSRESETREQ so we
  // never mistake the pre-reset S_HALT bit for post-reset halt and clear VC_CORERESET too early.
  uint32_t dhcsr_pre = 0U;
  if (!MemWrite32(kDemcr, 0x00000001U) || !FlushApWrites() ||
      !MemRead32(kDhcsr, dhcsr_pre) || !MemWrite32(kAircr, 0x05FA0004U))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }
  esp_rom_delay_us(5000);
  (void)DpWrite(0x00U, 0x1EU);  // Clear any SWD glitch during reset
  bool halted = false;
  const int64_t halt_deadline = esp_timer_get_time() + 150000LL;
  while (esp_timer_get_time() < halt_deadline)
  {
    uint32_t dhcsr = 0U;
    if (MemRead32(kDhcsr, dhcsr) && (dhcsr & (1U << 17U)) != 0U)
    {
      halted = true;
      break;
    }
    (void)MemWrite32(kDhcsr, 0xA05F0003U);
    esp_rom_delay_us(500);
  }
  if (!halted)
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }
  (void)MemWrite32(kDemcr, 0x00000000U);
  // Freeze IWDG/WWDG while debugged (DBGMCU_APB1_FZ = 0xE0042008)
  (void)MemWrite32(0xE0042008U, (1U << 12U) | (1U << 11U));

  uint8_t zero_ctrl[0x80] = {};
  if (!MemWriteBlock32(kCtrlAddr, zero_ctrl, sizeof(zero_ctrl)) ||
      !MemWriteBlock32(kCodeAddr, kStm32F4Loader, sizeof(kStm32F4Loader)) ||
      !WriteCoreReg(13U, kStackTop) || !WriteCoreReg(15U, kCodeAddr) ||
      !WriteCoreReg(16U, 0x01000000U) || !WriteCoreReg(20U, 0x00000001U) ||
      !MemWrite32(kDhcsr, 0xA05F0009U))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }

  uint32_t fl_status = 0U;
  if (!MemWrite32(kCtrlAddr + kCtrlSecCntOff, sec_cnt) ||
      !MemWrite32(kCtrlAddr + kCtrlCmdOff, 1U) || !FlushApWrites() ||
      !WaitLoaderIdle(700U, fl_status))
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
    static constexpr uint16_t kTrySizes[] = {8192U, 4096U, 2048U};
    for (uint16_t try_sz : kTrySizes)
    {
      decomp_buf_ = static_cast<uint8_t*>(heap_caps_malloc(try_sz, MALLOC_CAP_8BIT));
      if (decomp_buf_ != nullptr)
      {
        decomp_cap_ = try_sz;
        break;
      }
    }
    if (decomp_buf_ == nullptr)
    {
      // Fall back cleanly to uncompressed 960 B chunks (0 B heap needed)
      decomp_cap_ = 0U;
    }
  }

  attached_ = true;
  active_slot_ = 0U;
  pending_loader_ = false;
  pending_timeout_ms_ = 3000U;
  out = static_cast<uint16_t>(7U + sec_cnt * 4U);
  return true;
}

bool Service::ExecuteErase(uint32_t mask, bool async_mode, uint8_t* resp, uint16_t& out)
{
  uint32_t fl_status = 0U;
  if (mask != 0U)
  {
    if (!MemWrite32(kCtrlAddr + kCtrlEraseOff, mask) ||
        !MemWrite32(kCtrlAddr + kCtrlCmdOff, 2U) || !FlushApWrites())
    {
      resp[1] = static_cast<uint8_t>(Status::kSwdFail);
      out = 2U;
      return true;
    }
    if (async_mode)
    {
      // Overlap sector erase on STM32F4 Flash controller with uploading the first
      // WRITE_CHUNK into SRAM Ping buffer over AHB-AP; the first WRITE_CHUNK will
      // wait for erase completion before issuing cmd=3.
      pending_loader_ = true;
      pending_timeout_ms_ = 25000U;
      resp[1] = static_cast<uint8_t>(Status::kOk);
      WriteLe32(resp + 2U, 0U);
      out = 6U;
      return true;
    }
    if (!WaitLoaderIdle(25000U, fl_status))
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

bool Service::HandleEraseMask(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                              uint16_t& out)
{
  if (!attached_ || len < 4U || cap < 6U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  return ExecuteErase(static_cast<uint32_t>(ReadLe16(req + 2U)), false, resp, out);
}

bool Service::HandleEraseMask32(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                                uint16_t& out)
{
  if (!attached_ || len < 7U || cap < 6U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  const uint32_t mask = ReadLe32(req + 2U) & 0x00FFFFFFU;
  const bool async_mode = (req[6] & kEraseFlagAsync) != 0U;
  return ExecuteErase(mask, async_mode, resp, out);
}

bool Service::HandlePollStatus(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                               uint16_t& out)
{
  (void)req;
  if (!attached_ || len < 2U || cap < 7U)
  {
    resp[1] = static_cast<uint8_t>(attached_ ? Status::kBadArg : Status::kNotAttached);
    out = 2U;
    return true;
  }
  uint32_t cmd = 1U;
  if (!MemRead32(kCtrlAddr + kCtrlCmdOff, cmd))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }
  if (cmd != 0U)
  {
    resp[1] = static_cast<uint8_t>(Status::kOk);
    resp[2] = 1U;  // busy
    WriteLe32(resp + 3U, 0U);
    out = 7U;
    return true;
  }
  uint32_t fl_status = 0U;
  if (!MemRead32(kCtrlAddr + kCtrlStatusOff, fl_status))
  {
    resp[1] = static_cast<uint8_t>(Status::kSwdFail);
    out = 2U;
    return true;
  }
  pending_loader_ = false;
  pending_timeout_ms_ = 3000U;
  resp[1] = static_cast<uint8_t>(fl_status == 0U ? Status::kOk : Status::kFlashErr);
  resp[2] = 0U;  // idle
  WriteLe32(resp + 3U, fl_status);
  out = 7U;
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
    if (decomp_buf_ == nullptr || raw_len > decomp_cap_ ||
        !Lz4DecompressBlock(req + 11U, pay_len, decomp_buf_, decomp_cap_, dec_len) ||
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
  if (pending_loader_)
  {
    const uint32_t wait_ms = (pending_timeout_ms_ > 700U) ? 700U : pending_timeout_ms_;
    pending_timeout_ms_ = 700U;
    if (!WaitLoaderIdle(wait_ms, fl_status))
    {
      pending_loader_ = false;
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      WriteLe32(resp + 2U, 0x00010000U | (fl_status & 0xFFFFU));
      out = 6U;
      return true;
    }
    if (fl_status != 0U)
    {
      pending_loader_ = false;
      resp[1] = static_cast<uint8_t>(Status::kFlashErr);
      WriteLe32(resp + 2U, fl_status);
      out = 6U;
      return true;
    }
  }

  if ((flags & kWriteFlagResetCrc) != 0U)
  {
    if (!MemWrite32(kCtrlAddr + kCtrlCmdOff, 4U) || !FlushApWrites() ||
        !WaitLoaderIdle(500U, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      WriteLe32(resp + 2U, 0x00020000U | (fl_status & 0xFFFFU));
      out = 6U;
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
  pending_loader_ = true;
  pending_timeout_ms_ = 3000U;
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
  if (pending_loader_)
  {
    const uint32_t wait_ms = pending_timeout_ms_;
    pending_loader_ = false;
    pending_timeout_ms_ = 3000U;
    if (!WaitLoaderIdle(wait_ms, fl_status))
    {
      resp[1] = static_cast<uint8_t>(Status::kLoaderTimeout);
      out = 2U;
      return true;
    }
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
    decomp_cap_ = 0U;
  }
  resp[1] = static_cast<uint8_t>(fl_status == 0U ? Status::kOk : Status::kFlashErr);
  WriteLe32(resp + 2U, crc32);
  WriteLe32(resp + 6U, fl_status);
  out = 10U;
  return true;
}

}  // namespace KittyFlash

#endif  // ESP_PLATFORM
