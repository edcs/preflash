#include "esp_psram.h"

#include "preflash/board.h"

extern "C" size_t esp_psram_get_size(void) {
  return preflash::board().psram_bytes.value_or(0);
}

extern "C" bool esp_psram_is_initialized(void) {
  return preflash::board().psram_bytes.has_value();
}
