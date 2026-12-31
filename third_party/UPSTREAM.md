# Third-party provenance

## XRDAP-Core

- Upstream: `https://github.com/Jiu-xiao/XRDAP-Core`
- Base commit: `d98397f` plus the local multi-slot/radio work present in the source
  checkout used to assemble this repository.
- Local functional additions:
  - `xrdap/radio/hub_protocol.hpp`
  - `xrdap/radio/hub_host.hpp`
  - asynchronous four-deep `HubHost` pipeline with ordered USB submission, retry and legacy
    fallback gating
  - `xrdap/portability.hpp` for MSVC-compatible packed wire layouts
  - supporting `DapVendor::SetAuxCommand()` and RadioLink integration

## libxr

- Upstream: `https://github.com/xrobot-org/libxr`
- Base commit: `0a159c31` (`release/0.6-candidate`)
- Local compatibility change in `driver/esp/esp_uart_dma.cpp`: ESP-IDF 5.5.6 changed
  `gdma_buffer_mount_flags_t::mark_final` from an integer bit field to
  `gdma_final_node_link_type_t`. KittyLink selects `GDMA_FINAL_LINK_TO_NULL` and
  `GDMA_FINAL_LINK_TO_DEFAULT` on 5.5.6+ while preserving the old integer values on older
  5.5.x releases.

Both third-party trees retain their original licenses.

## XRDAP host library

- Path in KittyLink: `host/xrdap`
- Upstream: `https://github.com/Jiu-xiao/XRDAP-Host`
- Role: USB/control/sampling protocol library used by KittyLink and its own gateway.
- KittyLink-owned code lives separately in `host/kittylink-gateway` and uses the upstream
  crate name `xrdap` without renaming the dependency.
