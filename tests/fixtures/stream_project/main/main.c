#include <stdint.h>
#include <stdlib.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>
#include <string.h>

#include "bsp/audio.h"
#include "bsp/esp-bsp.h"
#include "cJSON.h"
#include "driver/i2s_std.h"
#include "driver/i2c_master.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_console.h"
#include "esp_io_expander.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_psram.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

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

static esp_codec_dev_handle_t s_speaker;

// The speaker, built by hand from an I2S channel up, as firmware that skips the board
// package does, and opened for stereo sound at 44.1 kHz.
static void open_speaker(void) {
  i2s_chan_handle_t tx = NULL;
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  chan_cfg.auto_clear = true;
  ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx, NULL));
  i2s_std_config_t std_cfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              .mclk = GPIO_NUM_5,
              .bclk = GPIO_NUM_16,
              .ws = GPIO_NUM_7,
              .dout = GPIO_NUM_6,
              .din = I2S_GPIO_UNUSED,
          },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx, &std_cfg));
  ESP_ERROR_CHECK(i2s_channel_enable(tx));

  audio_codec_i2s_cfg_t i2s_cfg = {.port = I2S_NUM_0, .tx_handle = tx};
  const audio_codec_data_if_t* data_if = audio_codec_new_i2s_data(&i2s_cfg);
  audio_codec_i2c_cfg_t i2c_cfg = {.port = 0, .addr = ES8311_CODEC_DEFAULT_ADDR};
  const audio_codec_ctrl_if_t* ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
  const audio_codec_gpio_if_t* gpio_if = audio_codec_new_gpio();
  es8311_codec_cfg_t es_cfg = {
      .ctrl_if = ctrl_if,
      .gpio_if = gpio_if,
      .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
      .pa_pin = -1,
      .use_mclk = true,
      .hw_gain = {.pa_voltage = 3.3, .codec_dac_voltage = 3.3},
  };
  const audio_codec_if_t* codec_if = es8311_codec_new(&es_cfg);
  esp_codec_dev_cfg_t dev_cfg = {
      .dev_type = ESP_CODEC_DEV_TYPE_OUT,
      .codec_if = codec_if,
      .data_if = data_if,
  };
  s_speaker = esp_codec_dev_new(&dev_cfg);
  esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 2, .sample_rate = 44100};
  ESP_ERROR_CHECK(esp_codec_dev_open(s_speaker, &fs) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL);
  ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(s_speaker, 60) == ESP_CODEC_DEV_OK ? ESP_OK : ESP_FAIL);
}

// Switches the amp on, as the board's power-amp pin does.
static void amp_on(void) {
  esp_io_expander_handle_t io = bsp_io_expander_init();
  ESP_ERROR_CHECK(esp_io_expander_set_dir(io, BSP_POWER_AMP_IO, IO_EXPANDER_OUTPUT));
  ESP_ERROR_CHECK(esp_io_expander_set_level(io, BSP_POWER_AMP_IO, true));
}

#define TONE_BLOCK_FRAMES 441

static void tone_task(void* arg) {
  const uint32_t ms = (uint32_t)(uintptr_t)arg;
  const uint32_t blocks = (ms * 44100 / 1000 + TONE_BLOCK_FRAMES - 1) / TONE_BLOCK_FRAMES;
  static int16_t block[TONE_BLOCK_FRAMES * 2];
  uint32_t frames = 0;
  const TickType_t start = xTaskGetTickCount();
  for (uint32_t b = 0; b < blocks; ++b) {
    for (int i = 0; i < TONE_BLOCK_FRAMES; ++i) {
      const int16_t v = (int16_t)(8000.0 * sin(2.0 * M_PI * 440.0 * (frames + i) / 44100.0));
      block[2 * i] = v;
      block[2 * i + 1] = v;
    }
    if (esp_codec_dev_write(s_speaker, block, sizeof block) != ESP_CODEC_DEV_OK) break;
    frames += TONE_BLOCK_FRAMES;
  }
  ESP_LOGI(TAG, "tone: wrote %u frames in %u ms", (unsigned)frames,
           (unsigned)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS));
  vTaskDelete(NULL);
}

static int tone_command(int argc, char** argv) {
  const uint32_t ms = argc > 1 ? (uint32_t)atoi(argv[1]) : 1000;
  xTaskCreatePinnedToCore(tone_task, "tone", 4096, (void*)(uintptr_t)ms, 4, NULL, 1);
  return 0;
}

// The errno names the script checks. Host values differ between Linux and macOS, so the
// log never carries the number.
static const char* errno_name(int e) {
  static char fallback[16];
  switch (e) {
    case ECONNABORTED: return "ECONNABORTED";
    case EHOSTUNREACH: return "EHOSTUNREACH";
    case ENETUNREACH: return "ENETUNREACH";
    default: snprintf(fallback, sizeof fallback, "errno%d", e); return fallback;
  }
}

static volatile bool s_stream_run;
static bool s_stream_task_up;
static char s_host[64];
static char s_port[8];

// One connect, as the reach command and the stream both start. Returns the socket or -1,
// with the call that failed in *failed and the name of why in *why. An address written as
// numbers needs no lookup, as in real firmware, so only a name goes to getaddrinfo.
static int open_socket(const char* host, const char* port, const char** failed, const char** why) {
  struct sockaddr_storage storage;
  struct sockaddr* addr = (struct sockaddr*)&storage;
  socklen_t addr_len = 0;
  int family = AF_INET;
  struct addrinfo* list = NULL;
  memset(&storage, 0, sizeof storage);
  struct sockaddr_in* v4 = (struct sockaddr_in*)&storage;
  if (inet_pton(AF_INET, host, &v4->sin_addr) == 1) {
    v4->sin_family = AF_INET;
    v4->sin_port = htons((uint16_t)atoi(port));
    addr_len = sizeof *v4;
  } else {
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    const int status = getaddrinfo(host, port, &hints, &list);
    if (status != 0 || list == NULL) {
      *failed = "getaddrinfo";
      *why = status == EAI_FAIL ? "EAI_FAIL" : "EAI_other";
      return -1;
    }
    family = list->ai_family;
    addr = list->ai_addr;
    addr_len = list->ai_addrlen;
  }
  const int fd = socket(family, SOCK_STREAM, 0);
  if (fd < 0) {
    *failed = "socket";
    *why = errno_name(errno);
    if (list) freeaddrinfo(list);
    return -1;
  }
  if (connect(fd, addr, addr_len) != 0) {
    *failed = "connect";
    *why = errno_name(errno);
    close(fd);
    if (list) freeaddrinfo(list);
    return -1;
  }
  if (list) freeaddrinfo(list);
  return fd;
}

static void stream_task(void* arg) {
  static int16_t block[TONE_BLOCK_FRAMES * 2];
  while (s_stream_run) {
    const char* failed = NULL;
    const char* why = NULL;
    const int fd = open_socket(s_host, s_port, &failed, &why);
    if (fd < 0) {
      ESP_LOGW(TAG, "stream: %s failed %s", failed, why);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    const int rcvbuf = 16384;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    ESP_LOGI(TAG, "stream: connected");
    size_t have = 0;
    uint32_t total = 0;
    TickType_t last = xTaskGetTickCount();
    while (s_stream_run) {
      const ssize_t got = recv(fd, (char*)block + have, sizeof block - have, 0);
      if (got <= 0) {
        ESP_LOGW(TAG, "stream: recv failed %s", got == 0 ? "closed" : errno_name(errno));
        break;
      }
      have += (size_t)got;
      total += (uint32_t)got;
      if (have == sizeof block) {
        esp_codec_dev_write(s_speaker, block, sizeof block);
        have = 0;
      }
      if (xTaskGetTickCount() - last >= pdMS_TO_TICKS(1000)) {
        last += pdMS_TO_TICKS(1000);
        ESP_LOGI(TAG, "stream: %u bytes", (unsigned)total);
      }
    }
    close(fd);
    if (s_stream_run) vTaskDelay(pdMS_TO_TICKS(1000));
  }
  s_stream_task_up = false;
  vTaskDelete(NULL);
}

static int stream_command(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "stop") == 0) {
    s_stream_run = false;
    return 0;
  }
  if (argc < 3 || s_stream_task_up) return 1;
  snprintf(s_host, sizeof s_host, "%s", argv[1]);
  snprintf(s_port, sizeof s_port, "%s", argv[2]);
  s_stream_run = true;
  s_stream_task_up = true;
  xTaskCreatePinnedToCore(stream_task, "stream", 6144, NULL, 4, NULL, 1);
  return 0;
}

static int reach_command(int argc, char** argv) {
  if (argc < 3) return 1;
  const char* failed = NULL;
  const char* why = NULL;
  const int fd = open_socket(argv[1], argv[2], &failed, &why);
  if (fd < 0) {
    ESP_LOGI(TAG, "reach: failed %s", why);
    return 0;
  }
  close(fd);
  ESP_LOGI(TAG, "reach: ok");
  return 0;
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
  add_command("tone", tone_command);
  add_command("stream", stream_command);
  add_command("reach", reach_command);
  esp_console_repl_t* repl = NULL;
  esp_console_repl_config_t config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
  esp_console_dev_usb_serial_jtag_config_t device = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_console_new_repl_usb_serial_jtag(&device, &config, &repl));
  ESP_ERROR_CHECK(esp_console_start_repl(repl));
}

void app_main(void) {
  ESP_LOGI(TAG, "psram: %u", (unsigned)esp_psram_get_size());
  ESP_ERROR_CHECK(bsp_i2c_init());
  open_speaker();
  bsp_display_start();
  amp_on();
  bsp_display_brightness_set(100);
  show_screen();
  xTaskCreate(wifi_task, "wifi", 4096, NULL, 3, NULL);
  start_console();
  ESP_LOGI(TAG, "ready");
}
