// SPDX-License-Identifier: Apache-2.0
#pragma once

// 固件使用 GCC/Clang，主机单元测试也可使用 MSVC。 / Firmware uses GCC/Clang while host
// unit tests may use MSVC.
#if defined(_MSC_VER)
#define XRDAP_PACK_BEGIN __pragma(pack(push, 1))
#define XRDAP_PACK_END __pragma(pack(pop))
#define XRDAP_PACKED
#else
#define XRDAP_PACK_BEGIN
#define XRDAP_PACK_END
#define XRDAP_PACKED __attribute__((packed))
#endif
