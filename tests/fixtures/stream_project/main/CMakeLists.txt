idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES json
                       PRIV_REQUIRES console driver esp_event esp_netif esp_psram esp_wifi
                                     freertos lvgl__lvgl)
