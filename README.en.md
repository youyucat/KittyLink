# KittyLink

KittyLink is a one-to-many USB/LAN wireless debug gateway for the Horco DAP_HS ESP32-S3.
One PC owns a transmitter probe over USB while up to eight receiver probes connect target
boards over 2.4 GHz. PCs B and C share the transmitter through a LAN gateway, each holding
a different receiver slot.

## Highlights

- Recovered Horco pinout and split SWDIO path:
  SWCLK GPIO37, SWDIO output GPIO47, SWDIO readback GPIO35, direction GPIO36, nRESET
  GPIO40, TDI/TDO GPIO39/38, UART1 GPIO42/41, WS2812 GPIO48, K-B GPIO21.
- Multi-slot RadioLink with independent per-slot host sessions and a `0x87` Hub command.
- Two mutually exclusive runtime images: RadioLink and Wi-Fi STA fallback.
- `xrdap-gateway`: transmitter USB ownership, one-time pairing code, persistent tokens,
  per-slot exclusive leases, TCP binary transport, and adaptive interactive-first scheduling.
- EmberProbe integration through a localhost CMSIS-DAP TCP bridge, preserving OpenOCD,
  flashing, GDB, RTT, variable sampling, peripherals, and RTOS views.

## Layout

- `firmware/esp32sx`: Horco ESP32-S3 firmware project
- `firmware/common`, `firmware/tests`: shared logic and host tests
- `third_party/xrdap-core`: RadioLink, Hub, sampling, and vendor protocols
- `third_party/libxr`: firmware dependency with the ESP-IDF 5.5.6 GDMA compatibility fix
- `host/xrdap-gateway`: USB-to-LAN gateway for computer A
- `host/xrdap`: host protocol library used by the gateway
- `firmware/bin`, `host/bin`: release binaries
- `docs`: hardware, architecture, protocol, and flashing notes

## Quick Start

On computer A:

```powershell
.\host\bin\xrdap-gateway.exe --listen 0.0.0.0:8765
```

The gateway prints a one-time six-digit pairing code. Add `--serial <serial>` when more
than one USB probe is attached.

On an unconfigured receiver, connect target power or standalone power, short-press K-B
(GPIO21), and release. The LED blinks quickly while participating in pairing. On a
configured receiver, hold for 3 seconds and release to pair again, or hold for 6 seconds
to clear its receiver identity.

On computers B and C, run `KittyLink: Connect receiver` in the KittyLink-enabled
EmberProbe, enter computer A's address, pairing code on first use, and choose a receiver
slot. Existing EmberProbe flashing, debug, RTT, live-variable, peripheral, and RTOS flows
then operate normally.

## Build

ESP-IDF 5.5.6 and Rust 1.85 or newer are required.

```powershell
.\scripts\build-all.ps1 -IdfPath D:\esp\v5.5.6\esp-idf
```

## Verification Scope

Automated verification covers complete ESP-IDF 5.5.6 firmware builds, split-pin SWD
electrical rules, multi-slot persistence and pairing gestures, two-slot Hub interleaving,
211 host-side radio/protocol tests, gateway authentication/leases/end-to-end forwarding/
fairness, and EmberProbe's virtual probe plus OpenOCD CMSIS-DAP TCP path.

Wireless range, aggregate board-to-board throughput, real target Flash/GDB/RTT, and
long-duration stability still require physical hardware acceptance testing.

## License

Apache-2.0. See `third_party/UPSTREAM.md` for third-party provenance and local changes.
