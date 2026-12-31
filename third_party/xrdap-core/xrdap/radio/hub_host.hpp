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
  using SubmitFn = bool (*)(void* ctx, uint32_t epoch, const uint8_t* resp, uint16_t len);

  static constexpr uint8_t kPipelineWindow = 4U;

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

  /// 是否还能接收指定槽位的异步入站命令。同一批流水线固定绑定一个槽位，避免在途应答
  /// 与射频身份切换交叉。 / Whether one more command for this slot can enter the async
  /// pipeline. One in-flight batch stays bound to one slot so radio identity changes cannot
  /// interleave with pending answers.
  bool CanAcceptAsync(uint8_t slot) const
  {
    return slot < Slots && slots_[slot].configured && pipe_count_ < kPipelineWindow &&
           (pipe_count_ == 0U || pipeline_slot_ == slot);
  }

  bool HasRoom() const { return pipe_count_ < kPipelineWindow; }

  /// 异步入队一条 DAP 命令；应答完成后按 USB 命令顺序通过 submit 提交 Hub 包装后的
  /// 0x87 应答。 / Enqueue one DAP command asynchronously; once complete, submit the
  /// Hub-wrapped 0x87 response in USB command order through submit.
  bool EnqueueAsync(uint8_t slot, const uint8_t* req, uint16_t len, uint32_t epoch,
                    SubmitFn submit, void* submit_ctx)
  {
    if (submit == nullptr || !CanAcceptAsync(slot) || req == nullptr || len == 0U ||
        len > kMaxMessage)
    {
      return false;
    }
    Slot& target = slots_[slot];
    if (pipe_count_ == 0U)
    {
      pipeline_slot_ = slot;
      pipeline_submit_ = submit;
      pipeline_submit_ctx_ = submit_ctx;
      if (!BindSlot(slot) || !ReachPeer(slot, target))
      {
        PipeSlot& failed = pipe_slots_[pipe_tail_];
        InitPipeSlot(failed, slot, req, len, epoch);
        SetPipeError(failed, slot);
        AdvancePipeTail();
        return true;
      }
    }
    const uint32_t hz = SwjClockHz(req, len);
    if (hz != 0U)
    {
      target.swd_hz = hz;
    }
    const uint32_t now = NowUs();
    PipeSlot& entry = pipe_slots_[pipe_tail_];
    InitPipeSlot(entry, slot, req, len, epoch);
    entry.seq = port_.NextCommandSequence();
    entry.execution_us = ExecutionUs(req, len, target.swd_hz);
    entry.wait_us = kPipeBaseWaitUs + entry.execution_us;
    entry.tx_count = FragmentCount(len, port_.Fragment());
    entry.begin_us = now;
    AdvancePipeTail();
    return true;
  }

  /// 推进异步 Hub 流水线：收应答、按 USB 顺序提交、超时重传并继续发送窗口内请求。
  /// Advance the async Hub pipeline: receive answers, submit in USB order, retransmit
  /// timeouts, and continue transmitting the in-flight window.
  bool PollAsync(uint32_t now, SubmitFn submit, void* submit_ctx)
  {
    if constexpr (Slots <= 1U)
    {
      (void)now;
      (void)submit;
      (void)submit_ctx;
      return false;
    }
    if (pipe_count_ == 0U)
    {
      return false;
    }
    pipeline_submit_ = submit != nullptr ? submit : pipeline_submit_;
    pipeline_submit_ctx_ = submit_ctx != nullptr ? submit_ctx : pipeline_submit_ctx_;
    bool progressed = false;
    RadioT& radio = port_.Radio();
    uint8_t* const rx = port_.Rx();

    // Step A: drain RX and reassemble answers for any slot in the window.
    for (uint8_t iteration = 0U; iteration < 16U; ++iteration)
    {
      radio.Poll();
      const int n = radio.Receive(rx);
      if (n == 0)
      {
        break;
      }
      if (n < kHeader || rx[0] != kAnswer)
      {
        continue;
      }
      const uint8_t sequence = rx[1];
      for (uint8_t offset = 0U; offset < pipe_count_; ++offset)
      {
        PipeSlot& entry = pipe_slots_[(pipe_head_ + offset) % kPipelineWindow];
        if (entry.state == PipeState::DONE || entry.seq != sequence)
        {
          continue;
        }
        const auto result = entry.reassembler.Add(rx, n, port_.Fragment());
        if (result == Reassembler::Result::COMPLETE)
        {
          FinishPipeReply(entry);
          entry.state = PipeState::DONE;
          ++completed_;
          const uint32_t rtt = now - entry.begin_us;
          last_rtt_us_ = rtt;
          if (rtt > max_rtt_us_)
          {
            max_rtt_us_ = rtt;
          }
          Slot& source = slots_[entry.slot];
          source.peer_lost = false;
          source.heard_us = now;
          source.session.OnSent(now);
          progressed = true;
        }
        else if (result == Reassembler::Result::REJECTED)
        {
          SetPipeError(entry, entry.slot);
          entry.state = PipeState::DONE;
          ++rejected_;
          progressed = true;
        }
        else if (result == Reassembler::Result::INCOMPLETE && entry.reassembler.LastFragmentNew())
        {
          entry.sent_us = now;
          entry.wait_us = kPacketWaitUs;
          progressed = true;
        }
        break;
      }
    }

    // Step B: USB responses must stay in request order.
    while (pipe_count_ > 0U && pipe_slots_[pipe_head_].state == PipeState::DONE)
    {
      PipeSlot& head = pipe_slots_[pipe_head_];
      if (pipeline_submit_ != nullptr &&
          !pipeline_submit_(pipeline_submit_ctx_, head.epoch, head.reply, head.reply_len))
      {
        break;
      }
      head.state = PipeState::FREE;
      pipe_head_ = static_cast<uint8_t>((pipe_head_ + 1U) % kPipelineWindow);
      --pipe_count_;
      progressed = true;
      now = NowUs();
    }
    if (pipe_count_ == 0U)
    {
      pipeline_slot_ = 0xFFU;
    }

    // Step C: expire or retransmit the oldest in-flight request.
    if (pipe_count_ > 0U && pipe_slots_[pipe_head_].state == PipeState::IN_FLIGHT)
    {
      now = NowUs();
      PipeSlot& oldest = pipe_slots_[pipe_head_];
      const uint32_t budget = kBudgetUs + oldest.execution_us;
      if (now - oldest.begin_us >= budget)
      {
        FailPipePipeline(oldest.slot);
        progressed = true;
      }
      else if (now - oldest.sent_us >= oldest.wait_us)
      {
        oldest.wait_us =
            oldest.wait_us * 2U < kMaxWaitUs ? oldest.wait_us * 2U : kMaxWaitUs;
        for (uint8_t offset = 0U; offset < pipe_count_; ++offset)
        {
          PipeSlot& entry = pipe_slots_[(pipe_head_ + offset) % kPipelineWindow];
          if (entry.state != PipeState::DONE)
          {
            entry.state = PipeState::PENDING_TX;
            entry.tx_frag = 0U;
            entry.reassembler.Reset();
          }
        }
        progressed = true;
      }
    }

    // Step D: pump one radio packet when the half-duplex transceiver is idle.
    for (uint8_t offset = 0U; offset < pipe_count_; ++offset)
    {
      PipeSlot& entry = pipe_slots_[(pipe_head_ + offset) % kPipelineWindow];
      if (entry.state != PipeState::PENDING_TX)
      {
        continue;
      }
      radio.Poll();
      if (radio.Sending())
      {
        break;
      }
      if (entry.tx_frag == 0U && entry.sends == 0U)
      {
        entry.begin_us = NowUs();
      }
      const uint16_t packet_len =
          BuildFragment(kCommand, entry.seq, entry.req, entry.req_len, port_.Fragment(),
                        entry.tx_frag, port_.Tx());
      const auto tx =
          radio.Send(port_.Tx(), static_cast<decltype(radio.MaxPayload())>(packet_len));
      if (tx == LibXR::ErrorCode::OK)
      {
        ++entry.tx_frag;
        progressed = true;
        if (entry.tx_frag >= entry.tx_count)
        {
          entry.state = PipeState::IN_FLIGHT;
          ++entry.sends;
          entry.sent_us = NowUs();
          if (entry.sends == 1U)
          {
            entry.wait_us = kPipeBaseWaitUs + entry.execution_us;
          }
        }
      }
      else if (tx != LibXR::ErrorCode::BUSY)
      {
        FailPipePipeline(entry.slot);
        progressed = true;
      }
      break;
    }
    return progressed;
  }

  uint8_t InFlight() const { return pipe_count_; }
  bool HasPendingTx() const
  {
    for (uint8_t offset = 0U; offset < pipe_count_; ++offset)
    {
      if (pipe_slots_[(pipe_head_ + offset) % kPipelineWindow].state ==
          PipeState::PENDING_TX)
      {
        return true;
      }
    }
    return false;
  }
  uint8_t PipelineSlot() const { return pipeline_slot_; }
  uint32_t LastRttUs() const { return last_rtt_us_; }
  uint32_t MaxRttUs() const { return max_rtt_us_; }
  uint32_t Completed() const { return completed_; }
  uint32_t Rejected() const { return rejected_; }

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
    DiscardAsync();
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
  enum class PipeState : uint8_t
  {
    FREE = 0,
    PENDING_TX,
    IN_FLIGHT,
    DONE,
  };

  struct PipeSlot
  {
    PipeState state = PipeState::FREE;
    uint8_t slot = 0xFFU;
    uint8_t seq = 0U;
    uint32_t epoch = 0U;
    uint16_t req_len = 0U;
    uint16_t reply_len = 0U;
    uint32_t begin_us = 0U;
    uint32_t sent_us = 0U;
    uint32_t wait_us = 0U;
    uint32_t execution_us = 0U;
    uint8_t sends = 0U;
    uint8_t tx_frag = 0U;
    uint8_t tx_count = 0U;
    uint8_t req[kMaxMessage] = {};
    uint8_t reply[kHubReplyOverhead + kMaxMessage] = {};
    Reassembler reassembler{reply + kHubReplyOverhead, kMaxMessage};
  };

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
  static constexpr uint32_t kPipeBaseWaitUs = 6'000U;
  static constexpr uint32_t kMaxWaitUs = 200'000U;
  static constexpr uint32_t kBudgetUs = 1'000'000U;
  static constexpr uint8_t kPipelineStorage = Slots > 1U ? kPipelineWindow : 1U;

  void InitPipeSlot(PipeSlot& entry, uint8_t slot, const uint8_t* req, uint16_t len,
                    uint32_t epoch)
  {
    entry.state = PipeState::PENDING_TX;
    entry.slot = slot;
    entry.seq = 0U;
    entry.epoch = epoch;
    entry.req_len = len;
    entry.reply_len = 0U;
    entry.begin_us = 0U;
    entry.sent_us = 0U;
    entry.wait_us = 0U;
    entry.execution_us = 0U;
    entry.sends = 0U;
    entry.tx_frag = 0U;
    entry.tx_count = 0U;
    std::memcpy(entry.req, req, len);
    entry.reassembler.Reset();
  }

  void AdvancePipeTail()
  {
    pipe_tail_ = static_cast<uint8_t>((pipe_tail_ + 1U) % kPipelineWindow);
    ++pipe_count_;
  }

  void SetPipeError(PipeSlot& entry, uint8_t slot)
  {
    entry.reply[0] = kHubCommand;
    entry.reply[1] = static_cast<uint8_t>(HubStatus::kRadioError);
    entry.reply[2] = slot;
    entry.reply[3] = 0U;
    entry.reply[4] = 0U;
    entry.reply_len = kHubReplyOverhead;
  }

  void FinishPipeReply(PipeSlot& entry)
  {
    const uint16_t payload_len = entry.reassembler.Size();
    entry.reply[0] = kHubCommand;
    entry.reply[1] = static_cast<uint8_t>(HubStatus::kOk);
    entry.reply[2] = entry.slot;
    entry.reply[3] = static_cast<uint8_t>(payload_len);
    entry.reply[4] = static_cast<uint8_t>(payload_len >> 8U);
    const uint16_t clamped = ClampDapInfoPacketSizeResponse(
        entry.req, entry.req_len, entry.reply + kHubReplyOverhead, payload_len);
    entry.reply[3] = static_cast<uint8_t>(clamped);
    entry.reply[4] = static_cast<uint8_t>(clamped >> 8U);
    entry.reply_len = static_cast<uint16_t>(kHubReplyOverhead + clamped);
  }

  void FailPipePipeline(uint8_t slot)
  {
    for (uint8_t offset = 0U; offset < pipe_count_; ++offset)
    {
      PipeSlot& entry = pipe_slots_[(pipe_head_ + offset) % kPipelineWindow];
      if (entry.state != PipeState::DONE)
      {
        SetPipeError(entry, entry.slot);
        entry.state = PipeState::DONE;
      }
    }
    if (slot < Slots)
    {
      Slot& source = slots_[slot];
      source.peer_lost = true;
      (void)source.session.OnDisconnect();
    }
  }

  void DiscardAsync()
  {
    for (uint8_t i = 0U; i < kPipelineStorage; ++i)
    {
      pipe_slots_[i].state = PipeState::FREE;
    }
    pipe_head_ = 0U;
    pipe_tail_ = 0U;
    pipe_count_ = 0U;
    pipeline_slot_ = 0xFFU;
    pipeline_submit_ = nullptr;
    pipeline_submit_ctx_ = nullptr;
  }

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
  PipeSlot pipe_slots_[kPipelineStorage]{};
  SubmitFn pipeline_submit_ = nullptr;
  void* pipeline_submit_ctx_ = nullptr;
  uint8_t pipeline_slot_ = 0xFFU;
  uint8_t pipe_head_ = 0U;
  uint8_t pipe_tail_ = 0U;
  uint8_t pipe_count_ = 0U;
  uint32_t last_rtt_us_ = 0U;
  uint32_t max_rtt_us_ = 0U;
  uint32_t completed_ = 0U;
  uint32_t rejected_ = 0U;
  uint8_t bound_slot_ = 0xFFU;
  uint32_t bound_epoch_ = 0U;
};

}  // namespace XrDap::Radio
