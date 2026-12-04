// Firmware is often C. These call the runtime the way C firmware does, so a header that only
// works from C++ fails to build here.
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

static StaticSemaphore_t s_lock_buffer;

int from_c_static_mutex(void) {
  SemaphoreHandle_t lock = xSemaphoreCreateMutexStatic(&s_lock_buffer);
  if (lock == NULL) return -1;
  int ok = xSemaphoreTake(lock, portMAX_DELAY) == pdTRUE && xSemaphoreGive(lock) == pdTRUE;
  vSemaphoreDelete(lock);
  return ok ? 0 : -2;
}

// A setting read at boot, with "not found" meaning "use the default".
int32_t from_c_setting(const char* key, int32_t fallback, int32_t store) {
  nvs_handle_t handle;
  if (nvs_open("settings", NVS_READWRITE, &handle) != ESP_OK) return -1;
  int32_t value = fallback;
  esp_err_t err = nvs_get_i32(handle, key, &value);
  if (err == ESP_ERR_NVS_NOT_FOUND) value = fallback;
  if (store != fallback && nvs_set_i32(handle, key, store) == ESP_OK) nvs_commit(handle);
  nvs_close(handle);
  return value;
}
