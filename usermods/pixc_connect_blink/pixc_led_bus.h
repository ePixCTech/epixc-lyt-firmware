#pragma once

#ifndef LED_TYPES
  #define LED_TYPES DEFAULT_LED_TYPE
#endif

namespace pixc_led_bus {

  struct Width {
    const char* channels;
    uint8_t     type;
    uint8_t     autoWhite;
  };

  static constexpr Width kWidths[] = {
    { "RGB",  TYPE_WS2812_RGB,  RGBW_MODE_MANUAL_ONLY },
    { "RGBW", TYPE_SK6812_RGBW, RGBW_MODE_DUAL        },
  };
  static constexpr size_t kWidthCount = sizeof(kWidths) / sizeof(kWidths[0]);

  constexpr bool sameText(const char* a, const char* b) {
    return *a == *b && (*a == '\0' || sameText(a + 1, b + 1));
  }

  constexpr int indexOfType(uint8_t type, size_t i = 0) {
    return i >= kWidthCount ? -1 : (kWidths[i].type == type ? (int)i : indexOfType(type, i + 1));
  }

  namespace guard {
    constexpr unsigned kCompiledTypes[] = {LED_TYPES};
    constexpr size_t kCompiledCount = sizeof(kCompiledTypes) / sizeof(kCompiledTypes[0]);

    constexpr bool everyCompiledTypeIsPushable(size_t i = 0) {
      return i >= kCompiledCount
           ? true
           : (indexOfType((uint8_t)kCompiledTypes[i]) >= 0 && everyCompiledTypeIsPushable(i + 1));
    }
  }

  static_assert(guard::everyCompiledTypeIsPushable(),
    "LED_TYPES names a bus type that pixc_led_bus::kWidths cannot produce. The compiled-in bus is "
    "what a device runs until the cloud tells it otherwise, so every value it can take has to be a "
    "value the cloud can also set — otherwise a unit can end up on a width that no config push is "
    "able to correct, which is exactly the state the RGBW SKU shipped in. Either add the width to "
    "kWidths above (and to the server's strip table, or the string will never arrive), or put "
    "LED_TYPES back to one of the types already listed.");

  inline const Width* find(const char* channels) {
    if (channels == nullptr || channels[0] == '\0') return nullptr;
    for (size_t i = 0; i < kWidthCount; i++) {
      if (strcasecmp(channels, kWidths[i].channels) == 0) return &kWidths[i];
    }
    return nullptr;
  }

}
