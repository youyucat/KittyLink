// SPDX-License-Identifier: Apache-2.0
#pragma once

// 多接收端主机的独立会话层。每个槽位保存自己的 HostSession、SWD 时钟和链路身份；调用方
// 可以把来自多个客户端的 DAP 包按任意公平策略交错送入 Forward()，各接收端的 DAP 状态、
// 采样和连接不会互相清除。无线传输仍使用现有 COMMAND / ANSWER / PING / PONG 包，因此每个
// 接收端继续运行普通 RemoteLink。
//
// Independent per-slot host sessions for a 1-to-N transmitter. Every slot keeps its own
// HostSession, SWD clock and radio identity. A gateway may interleave DAP packets from
// multiple clients through Forward(); target DAP state, sampling and connections do not
// reset one another. The radio still uses the existing COMMAND / ANSWER / PING / PONG
// packets, so every receiver keeps running the ordinary RemoteLink.

#include <cstdint>
#include <cstring>

#include "xrdap/protocol/dap_cmd.hpp"
#include "xrdap/radio/forwarding.hpp"
#include "xrdap/radio/hub_protocol.hpp"
#include "xrdap/radio/identity.hpp"
#include "xrdap/radio/packet.hpp"
#include "xrdap/radio/peer_table.hpp"
#include "xrdap/radio/radio_port.hpp"
#include "xrdap/radio/session.hpp"
#include "xrdap/radio/settings.hpp"

namespace XrDap::Radio
{

template <typename RadioT, uint8_t Slots = kMaxPeerSlots>
class HubHost
{
  static_assert(Slots >= 1U && Slots <= kMaxPeerSlots, "HubHost needs 1 to 8 slots");

 public:
  using PeerMacFn = void (*)(void* ctx, bool has_peer, const uint8_t* peer_uid);

  HubHost(RadioPort<RadioT>& port, PeerMacFn peer_mac = nullptr, void* peer_mac_ctx = nullptr)
      : port_(port), peer_mac_(peer_mac), peer_mac_ctx_(peer_mac_ctx)
  {
  }

  void SetPeerMacHook(PeerMacFn peer_mac, void* peer_mac_ctx)
  {
    peer_mac_ = peer_mac;
    peer_mac_ctx_ = peer_mac_ctx;
  }

  /// 更新一个槽位的只读绑定信息。链路身份改变时结束该槽位旧会话，避免把命令发到旧对端。
  /// Update the binding of one slot. A changed radio identity ends the old session so no
  /// command can be delivered to the previous peer.
  void Configure(uint8_t slot, bool valid, Rate rate, uint32_t link_id, const uint8_t* peer_uid)
  {
    if (slot >= Slots)
    {
      return;
    }
    Slot& s = slots_[slot];
    const bool was_bound = bound_slot_ == slot;
    if (!valid)
    {
      s = Slot{};
      if (was_bound)
      {
        bound_slot_ = 0xFFU;
        bound_epoch_ = 0U;
      }
      return;
    }
    const bool changed = !s.configured || s.link_id != link_id ||
                         std::memcmp(s.peer_uid, peer_uid, kUidSize) != 0;
    if (changed)
    {
      if (was_bound)
      {
        bound_slot_ = 0xFFU;
        bound_epoch_ = 0U;
      }
      const bool active = s.session.Active();
      s = Slot{};
      s.configured = true;
      s.rate = rate;
      s.link_id = link_id;
      std::memcpy(s.peer_uid, peer_uid, kUidSize);
      if (active)
      {
        // 旧会话已经不归本槽位使用；下一次 Forward 会以新会话号重新建立。
        // The old session no longer belongs to this slot; the next Forward starts a
        // fresh session id.
      }
    }
    else
    {
      s.rate = rate;
    }
  }

  /// 转发一条 DAP 命令并同步等待应答。调用方负责并发公平策略；此函数一次只操作一个槽位。
  /// Forward one DAP command and wait for its answer. The caller owns the fairness policy;
  /// this call touches one slot only.
  bool Forward(uint8_t slot, const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
               uint16_t& out)
  {
    out = 0U;
    if (slot >= Slots || req == nullptr || resp == nullptr || len == 0U ||
        len > kMaxMessage || cap < 2U)
    {
      return false;
    }
    Slot& s = slots_[slot];
    if (!s.configured || !BindSlot(slot))
    {
      return false;
    }
    const uint32_t hz = SwjClockHz(req, len);
    if (hz != 0U)
    {
      s.swd_hz = hz;
    }
    if (!ReachPeer(slot, s))
    {
      return false;
    }
    const bool disconnect = IsCommand(req, len, DapCmd::DISCONNECT);
    bool ok = Exchange(req, len, resp, cap, out, ExecutionUs(req, len, s.swd_hz));
    if (disconnect)
    {
      if (s.session.OnDisconnect())
      {
        (void)BindSlot(slot);
        (void)port_.Ping(0U, port_.kPingBudgetUs);
      }
      s.peer_lost = false;
    }
    if (ok)
    {
      s.peer_lost = false;
      s.heard_us = NowUs();
      s.session.OnSent(s.heard_us);
    }
    else
    {
      s.peer_lost = true;
    }
    return ok;
  }

  /// 客户端释放槽位：结束远端会话，下一次命令重新建立 DAP_Connect。
  /// Client releases a slot: end the remote session so the next command starts a fresh
  /// DAP_Connect.
  void Close(uint8_t slot)
  {
    if (slot >= Slots)
    {
      return;
    }
    Slot& s = slots_[slot];
    if (!s.configured)
    {
      return;
    }
    if (s.session.OnDisconnect())
    {
      (void)BindSlot(slot);
      (void)port_.Ping(0U, port_.kPingBudgetUs);
    }
    s.peer_lost = false;
  }

  /// 主循环心跳和空闲结束。只有到期的槽位才切换一次射频身份。
  /// Heartbeat and idle expiry in the main loop. Radio identity changes only for due slots.
  void Serve()
  {
    const uint32_t now = NowUs();
    for (uint8_t i = 0U; i < Slots; ++i)
    {
      Slot& s = slots_[i];
      if (!s.configured)
      {
        continue;
      }
      const HostSession::Action action = s.session.Tick(now);
      if (action == HostSession::Action::NONE || !BindSlot(i))
      {
        continue;
      }
      if (action == HostSession::Action::HEARTBEAT)
      {
        const auto res = port_.PingEx(s.session.Session(), port_.kPingBudgetUs, false, true);
        if (res == RadioPort<RadioT>::PingResult::OK)
        {
          s.peer_lost = false;
          s.heard_us = NowUs();
          s.session.OnSent(s.heard_us);
        }
        else
        {
          s.peer_lost = true;
        }
      }
      else
      {
        (void)port_.Ping(0U, port_.kPingBudgetUs);
        s.peer_lost = false;
      }
    }
  }

  /// 丢弃本层会话状态，不发空口包。用于切换普通 RadioLink 模式或开始配对。
  /// Drop host-side session state without sending packets, for switching back to normal
  /// RadioLink operation or entering pairing.
  void Reset()
  {
    bound_slot_ = 0xFFU;
    bound_epoch_ = 0U;
    for (uint8_t i = 0U; i < Slots; ++i)
    {
      if (slots_[i].configured)
      {
        (void)slots_[i].session.OnDisconnect();
        slots_[i].peer_lost = false;
        slots_[i].heard_us = 0U;
      }
    }
  }

  bool SlotActive(uint8_t slot) const
  {
    return slot < Slots && slots_[slot].session.Active();
  }

 private:
  struct Slot
  {
    bool configured = false;
    Rate rate = Rate::kHigh;
    uint32_t link_id = 0U;
    uint8_t peer_uid[kUidSize] = {};
    HostSession session{};
    uint32_t swd_hz = kDefaultSwdHz;
    uint32_t heard_us = 0U;
    bool peer_lost = false;
  };

  static constexpr uint32_t kQuietUs = 1'000'000U;

  bool BindSlot(uint8_t slot)
  {
    Slot& s = slots_[slot];
    if (bound_slot_ == slot && port_.Running() &&
        port_.StartEpoch() == bound_epoch_)
    {
      return true;
    }
    if (peer_mac_ != nullptr)
    {
      peer_mac_(peer_mac_ctx_, true, s.peer_uid);
    }
    const bool ok = port_.Start(s.rate, PairIdentity(s.link_id));
    if (ok)
    {
      port_.SetRunning(true);
      bound_slot_ = slot;
      bound_epoch_ = port_.StartEpoch();
    }
    else
    {
      bound_slot_ = 0xFFU;
      bound_epoch_ = 0U;
    }
    return ok;
  }

  bool ReachPeer(uint8_t slot, Slot& s)
  {
    const uint32_t now = NowUs();
    const bool fresh = s.session.OnCommand(now);
    bool ping = fresh || s.peer_lost || !s.session.Active() ||
                static_cast<uint32_t>(now - s.heard_us) >= kQuietUs;
    if (!ping)
    {
      return true;
    }
    if (!fresh && !s.session.Active())
    {
      s.session.OnCommand(now);
      ping = true;
    }
    if (!ping || !BindSlot(slot))
    {
      return false;
    }
    auto res = port_.PingEx(s.session.Session(), port_.kPingBudgetUs, false, !fresh);
    if (res == RadioPort<RadioT>::PingResult::PEER_RESET)
    {
      (void)s.session.OnDisconnect();
      (void)s.session.OnCommand(now);
      res = port_.PingEx(s.session.Session(), port_.kPingBudgetUs, false, false);
    }
    if (res != RadioPort<RadioT>::PingResult::OK)
    {
      s.peer_lost = true;
      return false;
    }
    s.peer_lost = false;
    s.heard_us = NowUs();
    s.session.OnSent(s.heard_us);
    return true;
  }

  bool Exchange(const uint8_t* req, uint16_t len, uint8_t* resp, uint16_t cap,
                uint16_t& out, uint32_t execution_us)
  {
    constexpr uint32_t kRetryBaseUs = 6'000U;
    constexpr uint32_t kRetryMaxUs = 200'000U;
    constexpr uint32_t kExchangeBudgetUs = 1'000'000U;
    if (!port_.Running() || len > kMaxMessage)
    {
      return false;
    }
    Reassembler answers(resp, cap);
    const uint8_t sequence = port_.NextCommandSequence();
    const uint32_t budget = kExchangeBudgetUs + execution_us;
    const uint32_t begin = NowUs();
    uint32_t wait = kRetryBaseUs + execution_us;
    uint8_t* const rx = port_.Rx();
    RadioT& radio = port_.Radio();
    while (static_cast<uint32_t>(NowUs() - begin) < budget)
    {
      port_.SendMessage(kCommand, sequence, req, len);
      const uint32_t deadline = NowUs() + wait;
      while (static_cast<int32_t>(deadline - NowUs()) > 0)
      {
        radio.Poll();
        const int n = radio.Receive(rx);
        if (n < kHeader || rx[0] != kAnswer || rx[1] != sequence)
        {
          continue;
        }
        const auto res = answers.Add(rx, n, port_.Fragment());
        if (res == Reassembler::Result::COMPLETE)
        {
          out = answers.Size();
          return true;
        }
        if (res == Reassembler::Result::REJECTED)
        {
          return false;
        }
      }
      wait = wait * 2U < kRetryMaxUs ? wait * 2U : kRetryMaxUs;
    }
    return false;
  }

  RadioPort<RadioT>& port_;
  PeerMacFn peer_mac_ = nullptr;
  void* peer_mac_ctx_ = nullptr;
  Slot slots_[Slots]{};
  uint8_t bound_slot_ = 0xFFU;
  uint32_t bound_epoch_ = 0U;
};

}  // namespace XrDap::Radio
