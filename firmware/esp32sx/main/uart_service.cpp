// SPDX-License-Identifier: Apache-2.0
#include "uart_service.hpp"

#include "config.hpp"

#if !CONFIG_XRDAP_BOARD_LITE
#include <atomic>

#include "esp_uart.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "probe_config.hpp"
#include "target_uart_protocol.hpp"
#include "target_cdc_port.hpp"
#include "xrdap/vendor/protocol.hpp"
#if !CONFIG_XRDAP_MODE_RADIO
#include "uart_tcp.hpp"
#endif

namespace XrDap
{
namespace
{
using Router = UartRouterCore<2048U>;

Router& GetRouter();

std::atomic<uint32_t> g_hub_uart_last_tick{0U};
bool g_hub_uart_active = false;

uint32_t NowMs()
{
  return static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

bool HubUartRecent()
{
  if (!g_hub_uart_active)
  {
    return false;
  }
  const uint32_t last = g_hub_uart_last_tick.load(std::memory_order_acquire);
  const uint32_t now = NowMs();
  if (static_cast<int32_t>(now - last) <= 15000)
  {
    return true;
  }
  g_hub_uart_active = false;
  return false;
}

void TouchHubUart()
{
  g_hub_uart_last_tick.store(NowMs(), std::memory_order_release);
  if (!g_hub_uart_active)
  {
    g_hub_uart_active = true;
    GetRouter().DiscardToExt();
  }
  GetRouter().SetRadioState(false, true);
}

Router& GetRouter()
{
  static Router router;
  return router;
}

TargetCdcPort& GetCdc()
{
  static TargetCdcPort cdc(LibXR::USB::Endpoint::EPNumber::EP2,
                           LibXR::USB::Endpoint::EPNumber::EP2,
                           LibXR::USB::Endpoint::EPNumber::EP3, 1024U, 1024U, 16U);
  return cdc;
}

LibXR::ESP32UART& GetTargetUart()
{
#if CONFIG_IDF_TARGET_ESP32S2
  constexpr size_t kBufBytes = 1024U;
#else
  constexpr size_t kBufBytes = 2048U;
#endif
  static LibXR::ESP32UART uart(
      static_cast<uart_port_t>(Config::kTargetUartPort), Config::kTargetUartTxGpio,
      Config::kTargetUartRxGpio, LibXR::ESP32UART::PIN_NO_CHANGE,
      LibXR::ESP32UART::PIN_NO_CHANGE,
      /*rx_buffer_size=*/kBufBytes, /*tx_buffer_size=*/kBufBytes, /*tx_queue_size=*/16U,
      LibXR::UART::Configuration{115200U, LibXR::UART::Parity::NO_PARITY, 8U, 1U},
      /*enable_dma=*/false);
  return uart;
}

struct CdcHookCtx
{
  Router* router;
  TargetUartService::IsrWakeFun dtr_wake;
  void* dtr_wake_ctx;
};

struct RouterTaskCtx
{
  Router* router;
  LibxrUartBytePort* cdc_port;
  LibxrUartBytePort* target_port;
};

}  // namespace

LibXR::USB::DeviceClass* TargetUartService::Init(WakeFun radio_wake, void* radio_wake_ctx,
                                                 IsrWakeFun dtr_wake, void* dtr_wake_ctx)
{
  Router& router = GetRouter();
  TargetCdcPort& cdc = GetCdc();
  (void)GetTargetUart();

  if (radio_wake != nullptr)
  {
    router.SetExtWakeCallback(radio_wake, radio_wake_ctx);
  }

  static CdcHookCtx hook_ctx{&router, dtr_wake, dtr_wake_ctx};
  cdc.SetHooks(
      [](void* ctx, bool in_isr, bool dtr, bool rts)
      {
        auto* hc = static_cast<CdcHookCtx*>(ctx);
        hc->router->OnCdcControlLineState(dtr, rts);
        if (hc->dtr_wake != nullptr)
        {
          hc->dtr_wake(hc->dtr_wake_ctx, in_isr);
        }
      },
      [](void* ctx, bool, const LibXR::UART::Configuration& cfg)
      { static_cast<CdcHookCtx*>(ctx)->router->OnCdcLineCoding(cfg); }, &hook_ctx);
  return &cdc;
}

bool TargetUartService::StartRouter()
{
  Router& router = GetRouter();
  TargetCdcPort& cdc = GetCdc();
  LibXR::ESP32UART& target_uart = GetTargetUart();

  static LibxrUartBytePort cdc_port(
      cdc, [](void* ctx) -> bool { return static_cast<TargetCdcPort*>(ctx)->IsBound(); },
      &cdc);
  static LibxrUartBytePort target_port(target_uart);
  static RouterTaskCtx task_ctx{&router, &cdc_port, &target_port};
  return xTaskCreatePinnedToCore(
             [](void* arg)
             {
               auto* ctx = static_cast<RouterTaskCtx*>(arg);
               for (;;)
               {
                 size_t moved = 0U;
                 for (uint32_t burst = 0U; burst < 8U; ++burst)
                 {
                   const size_t n = ctx->router->Pump(*ctx->cdc_port, *ctx->target_port);
                   moved += n;
                   if (n == 0U)
                   {
                     break;
                   }
                 }
                 vTaskDelay(moved != 0U ? 1U : pdMS_TO_TICKS(2U));
               }
             },
             "uart_router", Config::kUartRouterStack, &task_ctx,
             Config::kUartRouterPriority, nullptr,
#if CONFIG_IDF_TARGET_ESP32S3
             Config::kIoCore
#else
             Config::kSwdCore
#endif
             ) == pdPASS;
}

bool TargetUartService::StartTcpServer(int core)
{
#if !CONFIG_XRDAP_MODE_RADIO
  static UartTcpServer<Router> server(GetRouter(), Config::kUartTcpPort);
  return server.Start(core);
#else
  (void)core;
  return false;
#endif
}

Radio::UartPort* TargetUartService::RadioPort() { return &GetRouter().RadioPort(); }
bool TargetUartService::CdcDtr() { return GetRouter().CdcDtr(); }
bool TargetUartService::ConsumeCdcTxActivity()
{
  return GetRouter().ConsumeCdcTxActivity();
}
void TargetUartService::SetRadioState(bool use_remote, bool remote_active)
{
  if (HubUartRecent())
  {
    GetRouter().SetRadioState(false, true);
    return;
  }
  GetRouter().SetRadioState(use_remote, remote_active);
}
bool TargetUartService::TakePendingRadioTxConfig(Control::UartConfig& out)
{
  return GetRouter().TakePendingRadioTxConfig(out);
}
bool TargetUartService::TcpConnected() { return GetRouter().TcpConnected(); }
UartRouterStats TargetUartService::Stats() { return GetRouter().Stats(); }
Control::UartConfig TargetUartService::CurrentConfig()
{
  return GetRouter().CurrentConfig();
}
bool TargetUartService::SetConfigFromControl(const Control::UartConfig& cfg)
{
  return GetRouter().SetConfigFromControl(cfg);
}

bool TargetUartService::VendorRequestLength(const uint8_t* req, uint16_t avail,
                                            uint16_t& len)
{
  return TargetUartProtocol::RequestLength(req, avail, len);
}

bool TargetUartService::HandleVendorCommand(void*, const uint8_t* req, uint16_t len,
                                            uint8_t* resp, uint16_t cap, uint16_t& out)
{
  namespace P = TargetUartProtocol;
  out = 0U;
  if (req == nullptr || resp == nullptr || len < 2U || req[0] != P::kCmd ||
      cap < 2U)
  {
    return false;
  }
  using namespace XrDap::Vendor;
  resp[0] = P::kCmd;
  const auto op = static_cast<P::Op>(req[1]);
  if (op == P::Op::kHello)
  {
    if (len != 2U || cap < P::kHelloReplySize)
    {
      resp[1] = kStatusArg;
      out = 2U;
      return true;
    }
    const Control::UartConfig cfg = CurrentConfig();
    resp[1] = kStatusOk;
    resp[2] = P::kVersion;
    P::Put16(resp + 3, P::kMaxChunk);
    P::Put32(resp + 5, cfg.baud);
    resp[9] = static_cast<uint8_t>(Control::kUartFlagActive |
                                   Control::kUartFlagRemote);
    out = P::kHelloReplySize;
    return true;
  }
  if (op == P::Op::kClose)
  {
    if (len != 2U)
    {
      resp[1] = kStatusArg;
      out = 2U;
      return true;
    }
    g_hub_uart_active = false;
    g_hub_uart_last_tick.store(0U, std::memory_order_release);
    resp[1] = kStatusOk;
    out = 2U;
    return true;
  }
  if (op == P::Op::kConfig)
  {
    if (len != P::kConfigRequestSize || cap < P::kConfigReplySize)
    {
      resp[1] = (cap < 2U) ? kStatusResource : kStatusArg;
      out = 2U;
      return true;
    }
    Control::UartConfig cfg{};
    cfg.baud = P::Get32(req + 2);
    cfg.data_bits = req[6];
    cfg.parity = req[7];
    cfg.stop_bits = req[8];
    if (!Control::IsValidUartConfig(cfg) || !SetConfigFromControl(cfg))
    {
      resp[1] = kStatusArg;
      out = 2U;
      return true;
    }
    TouchHubUart();
    resp[1] = kStatusOk;
    P::Put32(resp + 2, cfg.baud);
    resp[6] = static_cast<uint8_t>(Control::kUartFlagActive |
                                   Control::kUartFlagRemote);
    out = P::kConfigReplySize;
    return true;
  }
  if (op != P::Op::kExchange)
  {
    resp[1] = kStatusArg;
    out = 2U;
    return true;
  }
  uint16_t checked = 0U;
  if (!P::RequestLength(req, len, checked) || checked != len ||
      cap < P::kExchangeReplyHeader)
  {
    resp[1] = kStatusArg;
    out = 2U;
    return true;
  }
  const uint16_t tx_len = P::Get16(req + 2);
  const uint16_t rx_cap = P::Get16(req + 4);
  const uint16_t room = static_cast<uint16_t>(cap - P::kExchangeReplyHeader);
  const uint16_t take = rx_cap < room ? rx_cap : room;
  TouchHubUart();
  Router& router = GetRouter();
  const uint16_t accepted = static_cast<uint16_t>(router.PushFromExt(req + 6, tx_len));
  const uint16_t received = static_cast<uint16_t>(router.PopToExt(
      resp + P::kExchangeReplyHeader, take));
  resp[1] = kStatusOk;
  P::Put16(resp + 2, accepted);
  P::Put16(resp + 4, received);
  out = static_cast<uint16_t>(P::kExchangeReplyHeader + received);
  return true;
}

}  // namespace XrDap
#endif
