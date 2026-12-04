#include <cstdint>
#include <cstdio>

#include "all.h"
#include "esp_http_server.h"
#include "header_only.h"
#include "sdkconfig.h"
// This component doesn't list thing in REQUIRES.
#include "test.h"
#include "thing.h"

extern const uint8_t hello_start[] asm("_binary_hello_txt_start");
extern const uint8_t hello_end[] asm("_binary_hello_txt_end");
extern const uint8_t notes_start[] asm("_binary_notes_txt_start");
extern const uint8_t notes_end[] asm("_binary_notes_txt_end");
extern const uint8_t later_start[] asm("_binary_later_txt_start");
extern const uint8_t later_end[] asm("_binary_later_txt_end");

extern "C" int from_folder_value(void);
extern "C" int lv_stand_in_os_none(void);
extern "C" int lv_stand_in_os_threads(void);
extern "C" int lv_stand_in_color_depth(void);
extern "C" int lv_stand_in_sdl(void);

extern "C" void app_main(void) {
  printf("hello from app_main\n");
  printf("CONFIG_THING_VALUE=%d\n", CONFIG_THING_VALUE);
  printf("CONFIG_THING_ENABLED=%d\n", CONFIG_THING_ENABLED);
  printf("CONFIG_THING_MASK=%#x\n", CONFIG_THING_MASK);
#ifdef CONFIG_THING_DISABLED
  printf("CONFIG_THING_DISABLED is defined\n");
#endif
  printf("CONFIG_THING_LIST=%s\n", CONFIG_THING_LIST);
  printf("CONFIG_THING_AFTER=%d\n", CONFIG_THING_AFTER);
  printf("CONFIG_IDF_TARGET=%s\n", CONFIG_IDF_TARGET);
  printf("thing=%d\n", thing_value());
  printf("header only=%d\n", HEADER_ONLY_VALUE);
  printf("reserved names=%d,%d\n", reserved_name_value(), ALL_VALUE);
  printf("from folder=%d\n", from_folder_value());
  printf("embedded=%.*s\n", static_cast<int>(hello_end - hello_start), hello_start);
  // A text file ends in a NUL that counts towards its length, as on ESP-IDF.
  printf("embedded text=%s length=%d\n", notes_start, static_cast<int>(notes_end - notes_start));
  printf("lvgl os_none=%d os_threads=%d color_depth=%d sdl=%d\n", lv_stand_in_os_none(), lv_stand_in_os_threads(),
         lv_stand_in_color_depth(), lv_stand_in_sdl());
  printf("added later=%s length=%d\n", later_start, static_cast<int>(later_end - later_start));
  printf("thing's folder=%s\n", THING_DIR_NAME);
#ifdef ESP_PLATFORM
  printf("ESP_PLATFORM is defined\n");
#endif
#ifdef PREFLASH
  printf("PREFLASH is defined\n");
#endif
#ifdef NDEBUG
  printf("asserts are off\n");
#endif
  // No include for this: the firmware's standard library brings it in.
  printf("clamped=%d\n", std::clamp(9, 1, 3));
  // ESP-IDF's defaults fill what the sdkconfig leaves out, and only that.
  printf("CONFIG_HTTPD_MAX_URI_LEN=%d\n", CONFIG_HTTPD_MAX_URI_LEN);
  printf("CONFIG_HTTPD_PURGE_BUF_LEN=%d\n", CONFIG_HTTPD_PURGE_BUF_LEN);
#ifndef CONFIG_LWIP_IPV6
  printf("CONFIG_LWIP_IPV6 is off\n");
#endif
  // ESP-IDF's server comes with every build, as it does on ESP-IDF. Port 0 needs no network.
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 0;
  httpd_handle_t server = nullptr;
  printf("httpd_start=%s\n", esp_err_to_name(httpd_start(&server, &config)));
  if (server) printf("httpd_stop=%s\n", esp_err_to_name(httpd_stop(server)));
  printf("app_main finished\n");
}
