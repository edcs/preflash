#pragma once

// ESP-IDF's way to turn one warning off around a few lines. A warning this compiler doesn't
// know is no reason to warn, so that's turned off first.
#define ESP_COMPILER_DIAGNOSTIC_PRAGMA_(text) _Pragma(#text)
#if defined(__clang__)
#define ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE(warning)                     \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(clang diagnostic push)                 \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(clang diagnostic ignored "-Wunknown-warning-option") \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(clang diagnostic ignored warning)
#define ESP_COMPILER_DIAGNOSTIC_POP(warning) ESP_COMPILER_DIAGNOSTIC_PRAGMA_(clang diagnostic pop)
#else
#define ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE(warning)    \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic push)  \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic ignored "-Wpragmas") \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic ignored warning)
#define ESP_COMPILER_DIAGNOSTIC_POP(warning) ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic pop)
#endif
