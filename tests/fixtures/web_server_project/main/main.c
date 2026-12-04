// Serves pages on port 80 with ESP-IDF's server, as a board on station Wi-Fi would, and
// announces itself over mDNS. No display.
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mdns.h"

static const char* TAG = "web";
static httpd_handle_t s_server = NULL;

static void serve(void);

static esp_err_t hello(httpd_req_t* req) {
  char query[64] = "";
  char name[32] = "nobody";
  if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK) {
    httpd_query_key_value(query, "name", name, sizeof name);
  }
  char body[64];
  snprintf(body, sizeof body, "hello %s", name);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_sendstr(req, body);
}

static esp_err_t echo(httpd_req_t* req) {
  char body[256];
  if (req->content_len >= sizeof body) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "too long");
  }
  size_t got = 0;
  while (got < req->content_len) {
    const int n = httpd_req_recv(req, body + got, req->content_len - got);
    if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (n <= 0) return ESP_FAIL;
    got += (size_t)n;
  }
  return httpd_resp_send(req, body, (ssize_t)got);
}

static esp_err_t chunks(httpd_req_t* req) {
  httpd_resp_send_chunk(req, "one,", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "two,", HTTPD_RESP_USE_STRLEN);
  httpd_resp_send_chunk(req, "three", HTTPD_RESP_USE_STRLEN);
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t go(httpd_req_t* req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/hello?name=go");
  return httpd_resp_send(req, NULL, 0);
}

static esp_err_t files(httpd_req_t* req) {
  char body[96];
  snprintf(body, sizeof body, "file %s", req->uri);
  return httpd_resp_sendstr(req, body);
}

static esp_err_t not_found(httpd_req_t* req, httpd_err_code_t error) {
  (void)error;
  return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "nothing here");
}

// httpd_stop waits for the server's own thread, so it runs from a task of its own.
static void restart_task(void* arg) {
  (void)arg;
  vTaskDelay(pdMS_TO_TICKS(100));  // lets the reply go first
  ESP_ERROR_CHECK(httpd_stop(s_server));
  s_server = NULL;
  serve();
  vTaskDelete(NULL);
}

static esp_err_t restart(httpd_req_t* req) {
  httpd_resp_sendstr(req, "restarting");
  xTaskCreate(restart_task, "restart", 4096, NULL, 3, NULL);
  return ESP_OK;
}

static esp_err_t ws(httpd_req_t* req) {
  if (req->method == HTTP_GET) return ESP_OK;  // the handshake
  uint8_t payload[128];
  httpd_ws_frame_t frame = {0};
  esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
  if (err != ESP_OK) return err;
  if (frame.len >= sizeof payload) return ESP_FAIL;
  frame.payload = payload;
  err = httpd_ws_recv_frame(req, &frame, frame.len);
  if (err != ESP_OK) return err;
  return httpd_ws_send_frame(req, &frame);
}

static void serve(void) {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.uri_match_fn = httpd_uri_match_wildcard;
  httpd_handle_t server = NULL;
  ESP_ERROR_CHECK(httpd_start(&server, &config));
  s_server = server;
  const httpd_uri_t uris[] = {
      {.uri = "/hello", .method = HTTP_GET, .handler = hello},
      {.uri = "/echo", .method = HTTP_POST, .handler = echo},
      {.uri = "/chunks", .method = HTTP_GET, .handler = chunks},
      {.uri = "/go", .method = HTTP_GET, .handler = go},
      {.uri = "/files/*", .method = HTTP_GET, .handler = files},
      {.uri = "/restart", .method = HTTP_GET, .handler = restart},
      {.uri = "/ws", .method = HTTP_GET, .handler = ws, .is_websocket = true},
  };
  for (size_t i = 0; i < sizeof uris / sizeof uris[0]; ++i) {
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &uris[i]));
  }
  ESP_ERROR_CHECK(httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, not_found));
  ESP_LOGI(TAG, "web: ready");
}

static void wifi_event(void* arg, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    ESP_LOGW(TAG, "wifi: disconnected");
    // A retry from here would run on the event loop, so a task waits out the second.
    xTaskNotifyGive((TaskHandle_t)arg);
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    ESP_LOGI(TAG, "wifi: got ip");
  }
}

static void wifi_task(void* arg) {
  (void)arg;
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
  snprintf((char*)config.sta.ssid, sizeof config.sta.ssid, "%s", "web-network");
  snprintf((char*)config.sta.password, sizeof config.sta.password, "%s", "web-password");
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
  ESP_ERROR_CHECK(esp_wifi_start());

  // The server starts once the event loop it posts to exists, before Wi-Fi joins, as
  // firmware often does: it waits for clients whatever the network is doing.
  serve();
  ESP_ERROR_CHECK(mdns_init());
  ESP_ERROR_CHECK(mdns_hostname_set("fixture"));
  ESP_ERROR_CHECK(mdns_service_add("Fixture", "_http", "_tcp", 80, NULL, 0));

  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_wifi_connect();
  }
}

void app_main(void) { xTaskCreate(wifi_task, "wifi", 4096, NULL, 3, NULL); }
