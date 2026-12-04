// The mDNS stand-in. It only remembers the host name, which is all firmware reads back.
#include "mdns.h"

#include <cstring>
#include <mutex>
#include <string>

#include "esp_log.h"

namespace {

const char* const TAG = "mdns";

struct State {
  std::mutex mutex;
  bool started = false;
  std::string hostname;
  std::string logged;  // the last name said, so a name set again isn't said again
};

State& state() {
  static State& s = *new State;
  return s;
}

esp_err_t if_started() {
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  return s.started ? ESP_OK : ESP_ERR_INVALID_STATE;
}

}  // namespace

extern "C" {

esp_err_t mdns_init(void) {
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.started = true;
  return ESP_OK;
}

void mdns_free(void) {
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  s.started = false;
  s.hostname.clear();
  s.logged.clear();
}

esp_err_t mdns_hostname_set(const char* hostname) {
  if (!hostname || std::strlen(hostname) >= MDNS_NAME_BUF_LEN) return ESP_ERR_INVALID_ARG;
  State& s = state();
  bool say = false;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (!s.started) return ESP_ERR_INVALID_STATE;
    s.hostname = hostname;
    say = s.logged != s.hostname;
    s.logged = s.hostname;
  }
  if (say) ESP_LOGI(TAG, "would answer as %s.local", hostname);
  return ESP_OK;
}

esp_err_t mdns_hostname_get(char* hostname) {
  if (!hostname) return ESP_ERR_INVALID_ARG;
  State& s = state();
  std::lock_guard<std::mutex> lock(s.mutex);
  if (!s.started || s.hostname.empty()) return ESP_ERR_INVALID_STATE;
  std::memcpy(hostname, s.hostname.c_str(), s.hostname.size() + 1);
  return ESP_OK;
}

esp_err_t mdns_instance_name_set(const char*) { return if_started(); }

esp_err_t mdns_service_add(const char*, const char*, const char*, uint16_t, mdns_txt_item_t[],
                           size_t) {
  return if_started();
}

esp_err_t mdns_service_remove(const char*, const char*) { return if_started(); }

esp_err_t mdns_service_remove_all(void) { return if_started(); }

esp_err_t mdns_service_instance_name_set(const char*, const char*, const char*) {
  return if_started();
}

esp_err_t mdns_service_txt_set(const char*, const char*, mdns_txt_item_t[], uint8_t) {
  return if_started();
}

esp_err_t mdns_service_txt_item_set(const char*, const char*, const char*, const char*) {
  return if_started();
}

esp_err_t mdns_service_port_set(const char*, const char*, uint16_t) { return if_started(); }

}  // extern "C"
