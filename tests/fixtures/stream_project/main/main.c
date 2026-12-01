#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "cJSON.h"
#include "driver/i2c_master.h"
#include "esp_console.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_psram.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char* TAG = "stream";

#define CONNECTED_BIT BIT0

static EventGroupHandle_t s_wifi_events;

static int json_command(int argc, char** argv) {
  const char* text = "{\"name\":\"stream\",\"items\":[1,2,3]}";
  cJSON* root = cJSON_ParseWithLength(text, strlen(text));
  if (root == NULL) return 1;
  const cJSON* name = cJSON_GetObjectItemCaseSensitive(root, "name");
  const cJSON* items = cJSON_GetObjectItemCaseSensitive(root, "items");
  int count = 0;
  const cJSON* item = NULL;
  cJSON_ArrayForEach(item, items) {
    if (cJSON_IsNumber(item)) ++count;
  }
  if (cJSON_IsString(name) && name->valuestring != NULL) {
    ESP_LOGI(TAG, "json: name=%s count=%d", name->valuestring, count);
  }
  cJSON_Delete(root);
  return 0;
}

// An address with a chip behind it answers, and one without doesn't.
static void probe_one(i2c_master_bus_handle_t bus, uint8_t address) {
  if (i2c_master_probe(bus, address, 100) == ESP_OK) {
    ESP_LOGI(TAG, "probe: 0x%02x ok", address);
  } else {
    ESP_LOGI(TAG, "probe: 0x%02x not found", address);
  }
}

static int probe_command(int argc, char** argv) {
  i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
  probe_one(bus, 0x18);
  probe_one(bus, 0x7e);

  i2c_device_config_t config = {
      .dev_addr_length = I2C_ADDR_BIT_LEN_7,
      .device_address = 0x18,
      .scl_speed_hz = 100000,
  };
  i2c_master_dev_handle_t scratch = NULL;
  ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &config, &scratch));
  ESP_ERROR_CHECK(i2c_master_bus_rm_device(scratch));
  ESP_LOGI(TAG, "probe: scratch device removed");
  return 0;
}

static void wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    const wifi_event_sta_disconnected_t* event = data;
    xEventGroupClearBits(s_wifi_events, CONNECTED_BIT);
    ESP_LOGW(TAG, "wifi: disconnected %d", event->reason);
    // A retry from here would run on the event loop, so a task waits out the second.
    xTaskNotifyGive((TaskHandle_t)arg);
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    xEventGroupSetBits(s_wifi_events, CONNECTED_BIT);
    ESP_LOGI(TAG, "wifi: got ip");
  }
}

static void wifi_task(void* arg) {
  s_wifi_events = xEventGroupCreate();
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_create_default_wifi_sta();
  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event,
                                             xTaskGetCurrentTaskHandle()));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event,
                                             xTaskGetCurrentTaskHandle()));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  wifi_config_t config = {0};
  snprintf((char*)config.sta.ssid, sizeof config.sta.ssid, "%s", "stream-network");
  snprintf((char*)config.sta.password, sizeof config.sta.password, "%s", "stream-password");
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
  ESP_ERROR_CHECK(esp_wifi_start());

  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_wifi_connect();
  }
}

static void show_screen(void) {
  bsp_display_lock(0);
  lv_obj_t* code = lv_qrcode_create(lv_screen_active());
  lv_qrcode_set_size(code, 200);
  lv_qrcode_set_dark_color(code, lv_color_black());
  lv_qrcode_set_light_color(code, lv_color_white());
  const char* link = "https://example.test/stream";
  lv_qrcode_update(code, link, strlen(link));
  lv_obj_center(code);
  lv_obj_set_style_border_color(code, lv_color_white(), 0);
  lv_obj_set_style_border_width(code, 8, 0);
  lv_obj_t* label = lv_label_create(lv_screen_active());
  lv_label_set_text(label, "Scan to stream");
  lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 40);
  lv_refr_now(NULL);
  bsp_display_unlock();
}

static void add_command(const char* name, esp_console_cmd_func_t func) {
  esp_console_cmd_t cmd = {.command = name, .func = func};
  ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
}

static void start_console(void) {
  add_command("json", json_command);
  add_command("probe", probe_command);
  esp_console_repl_t* repl = NULL;
  esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  esp_console_dev_usb_serial_jtag_config_t device = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&device, &config, &repl));
  ESP_ERROR_CHECK(esp_console_start_repl(repl));
}

void app_main(void) {
  ESP_LOGI(TAG, "psram: %u", (unsigned)esp_psram_get_size());
  ESP_ERROR_CHECK(bsp_i2c_init());
  bsp_display_start();
  bsp_display_brightness_set(100);
  show_screen();
  xTaskCreate(wifi_task, "wifi", 4096, NULL, 3, NULL);
  start_console();
  ESP_LOGI(TAG, "ready");
}
