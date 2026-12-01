#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// The size in bytes of the board file's PSRAM, or 0 when it names none.
size_t esp_psram_get_size(void);

// True when the board has PSRAM, which firmware would have found at boot.
bool esp_psram_is_initialized(void);

#ifdef __cplusplus
}
#endif
