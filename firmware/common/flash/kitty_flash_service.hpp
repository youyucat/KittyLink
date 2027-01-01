// SPDX-License-Identifier: Apache-2.0
// 接收端 ESP32-S3 核 1 执行的 KittyFlash (0x8A) 边缘极速烧录引擎（声明；实现位于 Flash 的 .cpp 中，不占 IRAM）。
#pragma once

#include <cstdint>

#include "kitty_flash_protocol.hpp"

#ifdef ESP_PLATFORM
#include "debug/swd.hpp"
#endif

namespace KittyFlash
{

#ifdef ESP_PLATFORM

class Service
{
 public:
  explicit Service(LibXR::Debug::Swd& swd) : swd_(swd) {}

  static bool HandleVendorCommand(void* ctx, const uint8_t* req, uint16_t len, uint8_t* resp,
                                  uint16_t cap, uint16_t& out);
  static bool VendorRequestLength(const uint8_t* req, uint16_t avail, uint16_t& len);

  bool Handle(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap, uint16_t& out);

 private:
  bool SwdXfer(bool ap, bool rnw, uint8_t addr, uint32_t wdata, uint32_t& rdata);
  bool DpWrite(uint8_t addr, uint32_t val);
  bool DpRead(uint8_t addr, uint32_t& val);
  bool ApWrite(uint8_t addr, uint32_t val);
  bool ApRead(uint8_t addr, uint32_t& val);
  bool MemWrite32(uint32_t addr, uint32_t val);
  bool MemRead32(uint32_t addr, uint32_t& val);
  bool FlushApWrites();
  bool MemWriteBlock32(uint32_t addr, const uint8_t* data, uint32_t bytes);
  bool WriteCoreReg(uint32_t reg_idx, uint32_t val);
  bool WaitLoaderIdle(uint32_t timeout_ms, uint32_t& status_out);

  bool HandleAttachLoad(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                        uint16_t& out);
  bool HandleEraseMask(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                       uint16_t& out);
  bool HandleEraseMask32(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                         uint16_t& out);
  bool HandlePollStatus(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                        uint16_t& out);
  bool ExecuteErase(uint32_t mask, bool async_mode, uint8_t* resp, uint16_t& out);
  bool HandleWriteChunk(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                        uint16_t& out);
  bool HandleFinishVerify(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                          uint16_t& out);

  LibXR::Debug::Swd& swd_;
  bool attached_ = false;
  uint8_t active_slot_ = 0U;
  bool pending_loader_ = false;
  uint32_t pending_timeout_ms_ = 3000U;
  uint8_t* decomp_buf_ = nullptr;
  uint16_t decomp_cap_ = 0U;
};

#endif  // ESP_PLATFORM

}  // namespace KittyFlash
