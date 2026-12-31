# Changelog

## v0.2.0 - 2026-12-31

### Performance

- Add a four-deep end-to-end DAP pipeline: DAPP v1 negotiation, plugin KLY1 in-flight
  requests, gateway ordered response writing and USB batching, and asynchronous `0x87` Hub
  forwarding on the transmitter.
- Keep DAP commands FIFO within each slot, preserve UART arbitration, and fall back to
  one-command forwarding when the transmitter does not advertise the new Hub pipeline
  feature bit.
- Coalesce same-slot pipelined requests before USB transfers and retain strict response
  ordering for `DAP_Connect`, transfers, `DAP_Disconnect`, and slot barriers.

### Validation

- Add simulated transmitter/receiver Hub pipeline tests covering four in-flight commands,
  ordered responses, and a 32-command CSMA throughput comparison.
- Add gateway tests proving four USB requests are submitted before replies are read and
  same-slot TCP responses remain in request order.

## v0.1.0 - 2026-12-29

First public KittyLink release.

### Features

- One USB transmitter shared by up to eight wireless receiver slots.
- KLY1 TCP gateway for local loopback and LAN clients.
- Pairing codes, persistent tokens, token revocation, exclusive active leases, FIFO waiting queues
  and automatic slot handoff.
- Per-slot independent DAP sessions and fair interactive/bulk scheduling.
- EmberProbe virtual CMSIS-DAP TCP probes, including multiple active receiver slots on one PC.
- OpenOCD flashing, debugging, RTT, sampling, peripherals and RTOS workflows.
- Per-slot target UART through vendor command `0x88`, Raw UART TCP, Agent MCP tools and optional
  com0com virtual COM ports.
- Horco DAP_HS ESP32-S3 pin mapping with split SWDIO output/readback/direction control.
- RadioLink merge image and mutually exclusive Wi-Fi fallback image.

### Fixes

- Clamp `DAP_Info(0xFF)` packet size to 1019 bytes across firmware, gateway and client so Hub packets
  remain within the 1024-byte USB limit.
- Reuse the active Hub radio binding across consecutive commands for the same slot.
- Ensure the previous remote session is closed before a queued client takes a slot.
- Avoid rescanning transmitter slots while a client is waiting in a lease queue.
- Keep UART waiting while the same slot is used for flashing, debugging, RTT or sampling.

### Naming And Provenance

- KittyLink-owned gateway, firmware artifacts, plugin resources and user documentation use
  `kittylink-*` names.
- Upstream XR-DAP components remain under their original names with attribution and license notices.

### Known Boundaries

- The transmitter has one 2.4 GHz radio. Slot concurrency is packet-level fair scheduling rather than
  multiple simultaneous RF front ends.
- RadioLink and Wi-Fi fallback images are mutually exclusive.
- Virtual COM provides byte-stream UART access without full modem-control or RTS/CTS support.
