// SPDX-License-Identifier: Apache-2.0
#pragma once

// 目标串口透传服务（实现位于 Flash 常驻翻译单元 uart_service.cpp，避免核 0 串口/CDC/
// TCP 代码落入 main.cpp 的 noflash IRAM 段）。
//
// Target UART passthrough service (implemented in Flash-resident uart_service.cpp so
// core-0 UART/CDC/TCP code stays out of main.cpp's noflash IRAM section).

#include <cstdint>

#include "uart_router.hpp"
#include "usb/device/device_class.hpp"
#include "xrdap/control/control.hpp"
#include "xrdap/radio/uart_channel.hpp"

namespace XrDap
{

class TargetUartService
{
 public:
  using WakeFun = void (*)(void* ctx);
  using IsrWakeFun = void (*)(void* ctx, bool in_isr);

  /// @brief 初始化 CDC 端口与目标 UART1（usb.Start 之前调用）/ Initialize CDC port and
  ///        target UART1 (call before usb.Start).
  static LibXR::USB::DeviceClass* Init(WakeFun radio_wake, void* radio_wake_ctx,
                                       IsrWakeFun dtr_wake, void* dtr_wake_ctx);

  /// @brief 启动核 0 串口路由任务 / Start the core-0 UART router task.
  static bool StartRouter();

  /// @brief 启动 Wi-Fi Raw TCP 3242 串口透传服务 / Start Wi-Fi Raw TCP 3242 UART server.
  static bool StartTcpServer(int core);

  static Radio::UartPort* RadioPort();
  static bool CdcDtr();
  static bool ConsumeCdcTxActivity();
  static void SetRadioState(bool use_remote, bool remote_active);
  static bool TakePendingRadioTxConfig(Control::UartConfig& out);
  static bool TcpConnected();
  static UartRouterStats Stats();
  static Control::UartConfig CurrentConfig();
  static bool SetConfigFromControl(const Control::UartConfig& cfg);

  /// @brief 0x88 Hub 串口厂商命令（核 1 执行上下文调用）/ 0x88 Hub UART vendor command
  ///        (called from the core-1 execution context).
  static bool HandleVendorCommand(void* ctx, const uint8_t* req, uint16_t len,
                                  uint8_t* resp, uint16_t cap, uint16_t& out);
  static bool VendorRequestLength(const uint8_t* req, uint16_t avail, uint16_t& len);
};

}  // namespace XrDap
