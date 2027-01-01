# KittyLink

> Current release: `v0.3.0`

KittyLink is a one-to-many wireless debug gateway for the **Horco DAP_HS ESP32-S3**:

- PC A connects one **transmitter** probe over USB.
- Up to 8 **receiver** probes connect target boards over a 2.4 GHz private RadioLink.
- PCs B and C share the transmitter over LAN and each holds a different receiver slot.
- Different PCs can work with different targets in parallel; multiple developers can also queue for one target slot and take turns automatically.
- One target slot still has only one active flasher/debugger at a time.
- Supported workflows include target flashing, OpenOCD debugging, RTT, live variables, peripherals, RTOS and target UART streaming.

> Important: multi-slot KittyLink is provided only by `kittylink-horco-s3-radio.bin`.
> `kittylink-horco-s3-wifi.bin` is a mutually exclusive single-machine Wi-Fi fallback image and does not provide the 0x87 Hub.

## Technical Provenance And Layers

KittyLink builds on CMSIS-DAP, SWD, RadioLink and related XR-DAP open-source foundations, and
uses `third_party/xrdap-core` and `host/xrdap` as upstream dependencies. Upstream code keeps
its original names, licenses and attribution.

On top of those foundations, KittyLink adds a resource-management layer for sharing probes
across multiple hosts:

- One USB transmitter serving multiple PCs and receiver slots.
- Client authentication, exclusive active leases, FIFO queues and automatic handoff.
- The KLY1 TCP gateway protocol, fair scheduling and LAN reconnect.
- A four-deep DAP pipeline spanning OpenOCD DAPP v1, the plugin connection, gateway USB
  batching and the transmitter `0x87` Hub async queue.
- **v0.3.0 Native `0x8A` KittyFlash edge programmer**: runs a 416 B STM32F407/F427 (up to 2 MB
  Dual-Bank) SRAM flashloader with hardware CRC32 sector-level incremental skip, 8 KB Ping-Pong
  double buffering, adaptive LZ4 compression and non-blocking async erase polling.
- A loopback fast path, local CMSIS-DAP TCP probe bridge and managed physical-probe policy.
- Per-slot target UART, virtual COM, Raw UART TCP and Agent UART MCP tools.

KittyLink-owned gateways, firmware artifacts, plugin resources and user documentation use
`kittylink-*` names.

## How It Works

```text
Target A <-- SWD/UART --> Receiver A --\
Target B <-- SWD/UART --> Receiver B ---+-- 2.4 GHz --> Transmitter (USB on PC A)
Target C <-- SWD/UART --> Receiver C --/                    |
                                                            | kittylink-gateway
                                                            | TCP 8765 (LAN)
                                      +---------------------+---------------------+
                                      |                                           |
                                 PC B (slot A)                               PC C (slot B)
```

The transmitter has one radio and one DAP execution engine. Multi-client concurrency is
packet-level scheduling, not independent full-rate radios. Each client keeps up to four DAP
requests in flight; consecutive requests for one slot are batched and returned in USB command
order, while background UART traffic gets a bounded fair turn. Each slot has one active
exclusive lease. Other PCs can join a FIFO queue and automatically receive the lease after the
current holder disconnects or yields.

## Features

- Horco DAP_HS pin mapping with split SWDIO output/readback/direction control.
- 8-slot RadioLink pairing, aliases, online scanning and receiver identity clearing.
- `0x87` Hub forwarding with independent per-slot DAP sessions.
- Four-deep end-to-end DAP pipelining across DAPP v1, KLY1 TCP, gateway USB batching and the
  transmitter Hub queue, with automatic single-packet fallback for older firmware.
- **Native `0x8A` KittyFlash edge programmer (new in v0.3.0)**:
  - 416 B position-independent STM32F407/F427 2 MB Dual-Bank (up to 24 sectors, Bank 2 `SNB = s + 4`)
    SRAM flashloader with `cpsid i`, clean `VC_CORERESET` + `SYSRESETREQ` reset-halt and watchdog freeze.
  - Per-sector hardware CRC32 incremental diff (skips unchanged sectors completely) + erased
    `0xFFFFFFFF` word skip + post-block burst hardware CRC32 verification.
  - 4-deep pipelined `WRITE_CHUNK` streaming, 8 KB Ping/Pong double buffering, MEM-AP TAR
    auto-incrementing SWD block writes, adaptive LZ4 heap negotiation (`8K -> 4K -> 2K -> raw`),
    and non-blocking `0x8A 0x05/0x06` async erase polling.
  - Built directly into **EmberProbe one-click flash** (`emberprobe.kittyLink.fastFlash`, with
    seamless OpenOCD fallback for non-STM32F4 targets or legacy receivers), plus standalone
    `kittylink-flash` CLI (`--dry-bench`, `--slots` batch flashing).
- `kittylink-gateway` with pairing codes, persistent tokens, slot leases, FIFO handoff and fair scheduling.
- EmberProbe virtual CMSIS-DAP TCP probe reusing OpenOCD flash, GDB, RTT, sampling, peripherals and RTOS.
- `0x88` target UART command over the Hub, using receiver UART1 (TX GPIO42 / RX GPIO41).
- UART arbitration: a slot returns `WAIT` while its DAP path is flashing/debugging/RTT/sampling.
- Virtual Windows COM through signed com0com, plus raw UART TCP and Agent MCP UART tools as a no-driver fallback.

## Hardware And Wiring

You need:

- One Horco DAP_HS ESP32-S3 board as the transmitter.
- One to eight matching boards as receivers.
- Target MCU boards.
- A USB data cable between PC A and the transmitter.
- PCs A, B and C on the same LAN/switch/hotspot.

### Horco Pinout

| Function | ESP32-S3 GPIO |
| --- | ---: |
| K-A / BOOT | 0 |
| K-B / pairing / clear / slot | 21 |
| UART1 TX | 42 |
| UART1 RX | 41 |
| SWCLK | 37 |
| SWDIO output | 47 |
| SWDIO readback input | 35 |
| SWDIO direction (SGM3157) | 36 |
| nRESET | 40 |
| TDI / TDO | 39 / 38 |
| WS2812 status LED | 48 |
| USB D- / D+ | 19 / 20 |

Minimum target SWD wiring:

```text
SWCLK -> target SWCLK
SWDIO -> target SWDIO
GND   -> target GND
```

Optional target UART wiring for receiver UART1:

```text
Receiver GPIO42 TX -> target RX
Receiver GPIO41 RX <- target TX
GND                -> target GND
```

## Step 1: Flash The Firmware

Flash the same Radio image to the transmitter and every receiver:

```text
firmware/bin/kittylink-horco-s3-radio.bin
```

This is a merged image (bootloader + partition table + app) and must be written at address `0x0`.

### Windows Flash Download Tool

1. Put the board into download mode: hold K-A / GPIO0 while powering/resetting.
2. Select ESP32-S3, the board COM port and baud rate `460800` or `115200`.
3. Add `kittylink-horco-s3-radio.bin` at address `0x0`.
4. **Tick the file checkbox.**
5. Click `START` and wait for `FINISH`.
6. Reset the board and leave download mode.

### esptool

```powershell
python -m esptool --chip esp32s3 -b 460800 `
  --before default_reset --after hard_reset write_flash `
  0x0 firmware\bin\kittylink-horco-s3-radio.bin
```

Use `-p COM5` if the port is not auto-detected.

Verify against `SHA256SUMS`:

```powershell
Get-FileHash firmware\bin\kittylink-horco-s3-radio.bin -Algorithm SHA256
Get-FileHash host\bin\kittylink-gateway.exe -Algorithm SHA256
```

Do not flash `kittylink-horco-s3-wifi.bin` for KittyLink multi-slot use.

## Step 2: Install EmberProbe On All PCs

Install the KittyLink-enabled EmberProbe VSIX on PCs A, B and C:

```powershell
code --install-extension KittyLink-EmberProbe-0.9.22-win32-x64.vsix
```

Reload VS Code after installation. Before connecting KittyLink, set EmberProbe's hardware
backend to **OpenOCD**. The KittyLink virtual probe uses the OpenOCD CMSIS-DAP TCP path;
`probe-rs` and `Near-DAP` cannot reuse it.

## Step 3: Configure PC A (Transmitter)

1. Connect the transmitter board to PC A with a USB data cable.
2. Open EmberProbe and expand the KittyLink card.
3. Click **Start gateway**. The extension starts its bundled `kittylink-gateway.exe`.
4. Note the LAN gateway address, the six-digit pairing code, and the receiver slots.

If more than one probe is attached on PC A, specify the USB serial:

```powershell
.\host\bin\kittylink-gateway.exe --serial <transmitter-serial> --listen 0.0.0.0:8765
```

Manual gateway launch:

```powershell
.\host\bin\kittylink-gateway.exe --listen 0.0.0.0:8765
```

Fixed pairing code:

```powershell
.\host\bin\kittylink-gateway.exe --fixed-pair-code 123456 --listen 0.0.0.0:8765
```

`0.0.0.0:8765` is the listen address on PC A. PCs B/C must connect to PC A's LAN IP,
for example `192.168.1.20:8765`. Allow TCP `8765` through PC A's Windows firewall.

### Pair A Receiver

A receiver needs target-board power or standalone power and does not connect to USB during pairing.

1. In PC A's KittyLink card click **Add receiver**.
2. Choose slot A/B/C or the next empty slot.
3. Short-press and release K-B / GPIO21 on the target receiver within 10 seconds.
4. The receiver LED blinks rapidly during pairing and turns green when ready.
5. The slot should show online and RSSI in the card.

Receiver button gestures:

- Unconfigured: short press K-B to join the current pairing.
- Configured: hold about 3 seconds and release to pair again.
- Hold about 6 seconds to clear the local receiver identity.

## Step 4: Connect PCs B And C

PCs B and C do not connect to the transmitter USB and do not run the gateway.

1. Open the KittyLink card in EmberProbe.
2. Click **Sign in** or **Connect receiver**.
3. Enter PC A's LAN address, for example `192.168.1.20:8765`.
4. On first use, enter the six-digit pairing code. A persistent token is stored afterwards.
5. Choose an online receiver slot. A busy slot can be selected to join its FIFO queue.

Network check from PC B/C:

```powershell
ping 192.168.1.20
Test-NetConnection 192.168.1.20 -Port 8765
```

After connecting:

- The slot is leased exclusively to this PC while it is active.
- If another PC holds the slot, this client waits in queue and connects automatically after the current holder yields.
- A `KittyLink CMSIS-DAP` virtual probe appears in Debugger Configuration.
- The extension creates a local CMSIS-DAP TCP bridge and selects the virtual probe.
- Existing OpenOCD flash, debug, RTT, sampling, peripheral and RTOS workflows can be used normally.

## Step 5: Flash And Debug The Target

1. Select the target MCU configuration/script.
2. Select the firmware ELF/HEX/BIN.
3. Click download in EmberProbe or press F5 to start debugging.
4. Use RTT, live variables, peripheral registers, RTOS tasks and data breakpoints as usual.

If target flashing fails:

1. Confirm KittyLink is still connected in the current VS Code window.
2. Check target power and SWCLK/SWDIO/GND wiring.
3. Confirm the hardware backend is OpenOCD and uses EmberProbe's bundled OpenOCD.
4. Confirm no other PC holds the same slot.
5. Reconnect the KittyLink slot if the local TCP bridge is stale.

## Step 6: Target UART, Virtual COM And Agent Access

Receiver UART1 is `GPIO42 TX / GPIO41 RX`, default `115200 8N1`. Configure baud rate,
data bits, parity and stop bits from the KittyLink card or with `uart_configure`.

### Virtual COM

1. Connect a kittyLink slot on PC B/C.
2. Click **Install / configure virtual COM**.
3. Accept the one-time Windows UAC prompt for signed com0com 3.0.0.0.
4. The card shows the Agent COM port and the internal bridge port.
5. Open the **Agent COM port** in a terminal, pyserial or the Agent.

Line settings are applied to the target receiver by KittyLink's UART configuration.
Changing the virtual COM DCB alone does not automatically reconfigure the physical target UART.

The virtual COM is a byte-stream COM. It does not emulate all physical UART features:
DTR/RTS/DSR/DCD/RI, hardware RTS/CTS flow control, Break, UART error flags and strict real-time timing.

### No-Driver Fallback

Without com0com, the card still shows a local raw UART TCP endpoint (`127.0.0.1:<port>`)
and Agent MCP tools are available:

- `uart_status`
- `uart_configure`
- `uart_read`
- `uart_write`
- `uart_close`

### Arbitration

While a slot is flashing, debugging, running RTT or sampling, UART requests wait and do
not interrupt the active operation. Other slots remain independent. High-rate target logs
can overflow the receiver's 2 KB UART ring while the probe is busy.

## Daily Checklist

PC A:

1. Power the transmitter, receivers and targets.
2. Start the KittyLink gateway.
3. Confirm the required slots are online.

PC B/C:

1. Connect to PC A's gateway.
2. Select a free receiver slot, or select a busy slot to queue for it.
3. Flash/debug/RTT or use the target UART.
4. Disconnect when done so the slot is released.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| Gateway says the 0x87 Hub is unsupported | The transmitter or receiver has old firmware or the Wi-Fi image. Flash `kittylink-horco-s3-radio.bin` on both ends |
| `Target UART over KittyLink: unavailable` | Update both transmitter and receiver to the firmware containing vendor command `0x88` |
| `0.0.0.0:8765` from PC B/C does nothing | Use PC A's LAN IP and allow TCP 8765 in Windows Firewall |
| Receiver offline/unknown | Check power, pairing, distance/antenna, and whether another PC owns it |
| Slot busy | Another PC is using the slot; click it to queue and wait for the holder to yield |
| Virtual probe not selectable | Connect the slot, set backend to OpenOCD and reload VS Code |
| OpenOCD says no matching CMSIS-DAP device | Make sure the request uses the KittyLink local TCP bridge; reconnect the slot; use bundled OpenOCD with the TCP patch |
| Virtual COM missing | Run Install/configure virtual COM and complete UAC, or use raw TCP/MCP |
| UART output missing or garbled | Cross TX/RX, connect GND, and configure the correct baud/data/parity/stop bits |
| UART reports waiting | A flash/debug/RTT/sampling operation owns the slot; wait for it to finish |
| Radio and Wi-Fi at the same time? | No. RadioLink and Wi-Fi images are separate mutually exclusive modes |

## Security

- The default pairing code is one-time use; successful authentication issues a persistent token.
- A fixed six-digit code is supported and applies after restarting the gateway.
- Revoking trusted PCs invalidates all stored tokens.
- Do not use `--no-auth` outside an isolated lab network.
- Expose TCP 8765 only on a trusted LAN.

## Repository Layout

| Path | Contents |
| --- | --- |
| `firmware/esp32sx` | Horco ESP32-S3 firmware project |
| `firmware/common`, `firmware/tests` | Shared firmware logic and host tests |
| `third_party/xrdap-core` | Multi-slot RadioLink, 0x87 Hub, 0x88 UART, sampling and vendor protocols |
| `third_party/libxr` | Firmware dependency with ESP-IDF 5.5.6 GDMA compatibility fix |
| `host/kittylink-gateway` | PC A USB-to-LAN gateway |
| `host/xrdap` | Host protocol library used by the gateway |
| `firmware/bin` | Prebuilt Radio and Wi-Fi merged images |
| `host/bin` | Windows x64 gateway executable |
| `scripts` | Firmware and gateway build scripts |
| `docs` | Hardware, flashing, architecture and compatibility documents |

## Build

Requirements: ESP-IDF 5.5.6 and Rust 1.85 or newer.

```powershell
.\scripts\build-all.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

Gateway only:

```powershell
cd host
cargo test -p kittylink-gateway
cargo build --release -p kittylink-gateway
```

Firmware only:

```powershell
.\scripts\build-firmware.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

## Verification Scope

Automated tests cover the Horco split SWDIO contract, multi-slot persistence and pairing
gestures, two-slot Hub interleaving, gateway authentication and leases, TCP forwarding and
fair scheduling, UART `WAIT` gating and `0x88` parsing, EmberProbe's OpenOCD TCP bridge, and
complete ESP-IDF 5.5.6 builds for both Radio and Wi-Fi images.

Wireless range, board-to-board throughput, target Flash/GDB/RTT, long-running UART and
different power/wiring setups still require hardware acceptance testing.

## Documentation

- [docs/BOARD.md](docs/BOARD.md): Horco pin mapping
- [docs/FLASHING.md](docs/FLASHING.md): firmware flashing
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): system architecture
- [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md): EmberProbe compatibility boundaries

## License

Apache-2.0. Third-party provenance and local changes are listed in `third_party/UPSTREAM.md`.
