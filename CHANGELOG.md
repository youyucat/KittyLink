# Changelog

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
