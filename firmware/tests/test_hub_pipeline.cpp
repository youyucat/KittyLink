// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <vector>

#include "radio_fakes.hpp"

using namespace XrDap;
using namespace XrDap::Radio;
using namespace RadioTest;

namespace
{

using MultiLink = RadioLink<FakeCsmaRadio, FakeExec, 4, kUartMaxChunk, kMaxPeerSlots>;
using WindowLink = RadioLink<FakeCsmaRadio, FakeExec, 4, kUartMaxChunk, 1U>;

struct QueuedUsbCommand
{
  std::vector<uint8_t> request;
  uint32_t epoch = 0U;
};

struct PipelineProbe
{
  std::deque<QueuedUsbCommand> queued;
  std::vector<QueuedUsbCommand> submitted;
  uint32_t taken = 0U;
  uint32_t taken_at_first_submit = 0U;

  static bool Take(void* ctx, uint8_t* out, uint16_t cap, uint16_t& len, uint32_t& epoch)
  {
    auto* self = static_cast<PipelineProbe*>(ctx);
    if (self->queued.empty())
    {
      return false;
    }
    const auto command = std::move(self->queued.front());
    self->queued.pop_front();
    if (command.request.size() > cap)
    {
      return false;
    }
    std::memcpy(out, command.request.data(), command.request.size());
    len = static_cast<uint16_t>(command.request.size());
    epoch = command.epoch;
    ++self->taken;
    return true;
  }

  static bool Submit(void* ctx, uint32_t epoch, const uint8_t* data, uint16_t len)
  {
    auto* self = static_cast<PipelineProbe*>(ctx);
    if (self->submitted.empty())
    {
      self->taken_at_first_submit = self->taken;
    }
    self->submitted.push_back(
        QueuedUsbCommand{{data, data + len}, epoch});
    return true;
  }
};

class MemPeerStore final : public Store, public PeerStore
{
 public:
  bool Save(const Settings& settings) override
  {
    saved = settings;
    return true;
  }

  bool SavePeers(const PeerTableData& peers) override
  {
    table = peers;
    return true;
  }

  bool SavePeersAndSettings(const PeerTableData& peers, const Settings& settings,
                            Store&) override
  {
    table = peers;
    saved = settings;
    return true;
  }

  Settings saved{};
  PeerTableData table{};
};

std::vector<uint8_t> HubCommand(uint8_t slot, const std::vector<uint8_t>& dap)
{
  std::vector<uint8_t> request(kHubRequestOverhead + dap.size(), 0U);
  request[0] = kHubCommand;
  request[1] = static_cast<uint8_t>(HubOp::kForward);
  request[2] = slot;
  request[3] = static_cast<uint8_t>(dap.size());
  request[4] = static_cast<uint8_t>(dap.size() >> 8U);
  std::memcpy(request.data() + kHubRequestOverhead, dap.data(), dap.size());
  return request;
}

struct HubBenchPair
{
  CsmaBus bus;
  FakeCsmaRadio host_radio{bus};
  FakeCsmaRadio remote_radio{bus};
  FakeExec host_exec;
  FakeExec remote_exec;
  MemPeerStore host_store;
  FakeStore remote_store;
  std::array<uint8_t, kUidSize> host_uid{0x10, 0x31, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0};
  std::array<uint8_t, kUidSize> remote_uid{0x20, 0x31, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1};
  uint32_t link_id = LinkId(host_uid.data(), remote_uid.data());
  MultiLink host;
  WindowLink remote;

  HubBenchPair()
      : host(host_radio, host_exec, host_store, host_uid.data()),
        remote(remote_radio, remote_exec, remote_store, remote_uid.data())
  {
    host_radio.SetPeer(&remote_radio);
    remote_radio.SetPeer(&host_radio);
    host_radio.on_poll = [&] { (void)remote.Service(); };

    PeerTableData table{};
    table.slots[0].valid = 1U;
    table.slots[0].link_id = link_id;
    std::memcpy(table.slots[0].peer_uid, remote_uid.data(), kUidSize);
    host.BeginWithPeers(Settings{}, table, host_store, false);

    Settings remote_settings{};
    remote_settings.paired = 1U;
    remote_settings.link_id = link_id;
    std::memcpy(remote_settings.peer_uid, host_uid.data(), kUidSize);
    remote.Begin(remote_settings, false);
  }

  void StartHubMode()
  {
    const auto connect = Command(Byte(DapCmd::CONNECT), 2);
    uint8_t response[kMaxMessage]{};
    uint16_t response_len = 0U;
    const auto first = HubCommand(0U, connect);
    CHECK(host.HandleHubCommand(first.data(), static_cast<uint16_t>(first.size()), response,
                                sizeof(response), response_len));
    CHECK_EQ(response_len, kHubReplyOverhead + 2U);
    CHECK_EQ(response[1], static_cast<uint8_t>(HubStatus::kOk));
  }
};

uint64_t RunSyncHubBenchmark(uint32_t count)
{
  VirtualClock::StartBeforeWrap(VirtualClock::kLeadUs);
  HubBenchPair pair;
  pair.StartHubMode();
  const uint64_t start = VirtualClock::Read();
  for (uint32_t i = 0U; i < count; ++i)
  {
    uint8_t response[kMaxMessage]{};
    uint16_t response_len = 0U;
    const auto command =
        HubCommand(0U, {0x05U, static_cast<uint8_t>(i & 0xFFU)});
    CHECK(pair.host.HandleHubCommand(command.data(),
                                     static_cast<uint16_t>(command.size()), response,
                                     sizeof(response), response_len));
    CHECK_EQ(response_len, kHubReplyOverhead + 2U);
  }
  return VirtualClock::Read() - start;
}

uint64_t RunPipelinedHubBenchmark(uint32_t count)
{
  VirtualClock::StartBeforeWrap(VirtualClock::kLeadUs);
  HubBenchPair pair;
  pair.StartHubMode();
  PipelineProbe probe;
  pair.host.SetUsbPipe(&PipelineProbe::Take, &PipelineProbe::Submit, &probe);
  for (uint32_t i = 0U; i < count; ++i)
  {
    probe.queued.push_back(
        {HubCommand(0U, {0x05U, static_cast<uint8_t>(i & 0xFFU)}), i + 1U});
  }
  const uint64_t start = VirtualClock::Read();
  for (uint32_t step = 0U; step < 1'000'000U && probe.submitted.size() < count; ++step)
  {
    (void)pair.host.Service();
  }
  const uint64_t elapsed = VirtualClock::Read() - start;
  CHECK_EQ(probe.submitted.size(), size_t(count));
  return elapsed;
}

}  // namespace

TEST(radio_hub_async_pipeline_batches_same_slot_and_preserves_order)
{
  VirtualClock::StartBeforeWrap(VirtualClock::kLeadUs);
  CsmaBus bus;
  FakeCsmaRadio host_radio(bus);
  FakeCsmaRadio remote_radio(bus);
  host_radio.SetPeer(&remote_radio);
  remote_radio.SetPeer(&host_radio);
  FakeExec host_exec;
  FakeExec remote_exec;
  MemPeerStore host_store;
  FakeStore remote_store;
  const uint8_t host_uid[kUidSize] = {0x10, 0x30, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0};
  const uint8_t remote_uid[kUidSize] = {0x20, 0x30, 1, 2, 3, 4, 5, 6, 7, 8, 9, 1};
  const uint32_t link_id = LinkId(host_uid, remote_uid);

  MultiLink host(host_radio, host_exec, host_store, host_uid);
  WindowLink remote(remote_radio, remote_exec, remote_store, remote_uid);
  host_radio.on_poll = [&] { (void)remote.Service(); };

  PeerTableData table{};
  table.slots[0].valid = 1U;
  table.slots[0].link_id = link_id;
  std::memcpy(table.slots[0].peer_uid, remote_uid, kUidSize);
  host.BeginWithPeers(Settings{}, table, host_store, false);

  Settings remote_settings{};
  remote_settings.paired = 1U;
  remote_settings.link_id = link_id;
  std::memcpy(remote_settings.peer_uid, host_uid, kUidSize);
  remote.Begin(remote_settings, false);

  PipelineProbe probe;
  host.SetUsbPipe(&PipelineProbe::Take, &PipelineProbe::Submit, &probe);

  // Start Hub mode with the legacy synchronous path, as the first command from the gateway does.
  const auto connect = Command(Byte(DapCmd::CONNECT), 2);
  uint8_t response[kMaxMessage]{};
  uint16_t response_len = 0U;
  const auto first = HubCommand(0U, connect);
  CHECK(host.HandleHubCommand(first.data(), static_cast<uint16_t>(first.size()), response,
                              sizeof(response), response_len));
  CHECK_EQ(response_len, kHubReplyOverhead + 2U);
  CHECK_EQ(response[1], static_cast<uint8_t>(HubStatus::kOk));

  for (uint8_t marker = 1U; marker <= 4U; ++marker)
  {
    probe.queued.push_back({HubCommand(0U, {0x05U, marker}), marker});
  }
  for (uint16_t i = 0U; i < 5000U && probe.submitted.size() < 4U; ++i)
  {
    (void)host.Service();
  }

  CHECK_EQ(probe.taken, 4U);
  CHECK_EQ(probe.taken_at_first_submit, 4U);
  CHECK_EQ(probe.submitted.size(), 4U);
  for (uint8_t i = 0U; i < 4U && i < probe.submitted.size(); ++i)
  {
    CHECK_EQ(probe.submitted[i].epoch, uint32_t(i + 1U));
    CHECK_EQ(probe.submitted[i].request.size(), 7U);
    CHECK_EQ(probe.submitted[i].request[0], kHubCommand);
    CHECK_EQ(probe.submitted[i].request[1], static_cast<uint8_t>(HubStatus::kOk));
    CHECK_EQ(probe.submitted[i].request[2], 0U);
    CHECK_EQ(probe.submitted[i].request[5], 0x05U);
    CHECK_EQ(probe.submitted[i].request[6], static_cast<uint8_t>(i + 1U));
  }
  CHECK_EQ(remote_exec.executed, 5U);
}

TEST(radio_hub_async_pipeline_reduces_sync_round_trip_overhead)
{
  constexpr uint32_t kCommands = 32U;
  const uint64_t sync_us = RunSyncHubBenchmark(kCommands);
  const uint64_t pipeline_us = RunPipelinedHubBenchmark(kCommands);
  std::printf("Hub 32-command simulation: synchronous %llu us, pipeline %llu us\n",
              static_cast<unsigned long long>(sync_us),
              static_cast<unsigned long long>(pipeline_us));
  CHECK(pipeline_us * 10U < sync_us * 9U);
}
