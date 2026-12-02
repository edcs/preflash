idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES console driver esp_event esp_netif esp_psram esp_wifi
                                     freertos lwip lvgl__lvgl)
