// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "driver/dedic_gpio.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "hal/dedic_gpio_cpu_ll.h"

namespace XrDap
{

/// 只读 CPU 专用 GPIO。用于外部双向缓冲把 SWDIO 输出和回读分开时建立独立输入通路。
///
/// CPU dedicated-GPIO input-only pin. Used when an external bidirectional buffer splits
/// SWDIO output and readback into separate pins.
/// @note 专用 GPIO 只能在创建它的核上访问 / Dedicated GPIO is core-affine.
class DedicGpioInput
{
 public:
  explicit DedicGpioInput(int gpio_num, bool pull_up = false)
  {
    const auto pin = static_cast<gpio_num_t>(gpio_num);
    gpio_reset_pin(pin);
    gpio_set_direction(pin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(pin, pull_up ? GPIO_PULLUP_ONLY : GPIO_FLOATING);

    int gpios[1] = {gpio_num};
    dedic_gpio_bundle_config_t cfg = {};
    cfg.gpio_array = gpios;
    cfg.array_size = 1;
    cfg.flags.in_en = 1;
    ESP_ERROR_CHECK(dedic_gpio_new_bundle(&cfg, &bundle_));
    ESP_ERROR_CHECK(dedic_gpio_get_in_mask(bundle_, &in_mask_));
  }

  /// 读取专用 GPIO 输入寄存器中本引脚的位 / Read this pin from the dedicated input
  /// register.
  inline __attribute__((always_inline)) bool Read() const
  {
    return (dedic_gpio_cpu_ll_read_in() & in_mask_) != 0U;
  }

  /// 返回本引脚在专用 GPIO 输入寄存器中的位 / Bit of this pin in the dedicated input
  /// register.
  uint32_t InMask() const { return in_mask_; }

 private:
  dedic_gpio_bundle_handle_t bundle_ = nullptr;
  uint32_t in_mask_ = 0U;
};

}  // namespace XrDap
