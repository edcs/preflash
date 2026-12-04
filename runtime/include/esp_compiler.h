#pragma once

// ESP-IDF's way to turn one warning off around a few lines, for GCC and Clang alike.
#define ESP_COMPILER_DIAGNOSTIC_PRAGMA_(text) _Pragma(#text)
#define ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE(warning) \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic push)    \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic ignored "-Wpragmas") \
  ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic ignored warning)
#define ESP_COMPILER_DIAGNOSTIC_POP(warning) ESP_COMPILER_DIAGNOSTIC_PRAGMA_(GCC diagnostic pop)
