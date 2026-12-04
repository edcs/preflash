#pragma once

// The espressif/mdns component's common calls, as a stand-in: nothing is announced or
// answered on the network, so <name>.local doesn't resolve, but firmware that announces
// itself builds and runs. Each call keeps what it's given and succeeds once mdns_init has
// run. Queries aren't here, so firmware that looks others up doesn't build rather than
// getting empty answers.

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MDNS_NAME_BUF_LEN 64

typedef struct {
  const char* key;
  const char* value;
} mdns_txt_item_t;

esp_err_t mdns_init(void);
void mdns_free(void);
esp_err_t mdns_hostname_set(const char* hostname);
// hostname has room for MDNS_NAME_BUF_LEN bytes.
esp_err_t mdns_hostname_get(char* hostname);
esp_err_t mdns_instance_name_set(const char* instance_name);
esp_err_t mdns_service_add(const char* instance_name, const char* service_type, const char* proto,
                           uint16_t port, mdns_txt_item_t txt[], size_t num_items);
esp_err_t mdns_service_remove(const char* service_type, const char* proto);
esp_err_t mdns_service_remove_all(void);
esp_err_t mdns_service_instance_name_set(const char* service_type, const char* proto,
                                         const char* instance_name);
esp_err_t mdns_service_txt_set(const char* service_type, const char* proto,
                               mdns_txt_item_t txt[], uint8_t num_items);
esp_err_t mdns_service_txt_item_set(const char* service_type, const char* proto,
                                    const char* key, const char* value);
esp_err_t mdns_service_port_set(const char* service_type, const char* proto, uint16_t port);

#ifdef __cplusplus
}
#endif
