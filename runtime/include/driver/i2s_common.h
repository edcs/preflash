#pragma once

#include "driver/gpio.h"
#include "driver/i2s_types.h"
#include "esp_err.h"
#include "hal/i2s_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define I2S_CHANNEL_DEFAULT_CONFIG(i2s_num, i2s_role) \
  {                                                   \
      .id = i2s_num,                                  \
      .role = i2s_role,                               \
      .dma_desc_num = 6,                              \
      .dma_frame_num = 240,                           \
      .auto_clear_after_cb = false,                   \
      .auto_clear_before_cb = false,                  \
      .allow_pd = false,                              \
      .intr_priority = 0,                             \
  }

#define I2S_GPIO_UNUSED GPIO_NUM_NC

// The DMA settings and interrupt priority are kept and do nothing: there is no DMA, and
// sound is written through the codec device.
typedef struct {
  i2s_port_t id;
  i2s_role_t role;
  uint32_t dma_desc_num;
  uint32_t dma_frame_num;
  union {
    bool auto_clear;
    bool auto_clear_after_cb;
  };
  bool auto_clear_before_cb;
  bool allow_pd;
  int intr_priority;
} i2s_chan_config_t;

// A handle for each out pointer that isn't null; both makes a full-duplex pair.
esp_err_t i2s_new_channel(const i2s_chan_config_t* chan_cfg, i2s_chan_handle_t* ret_tx_handle,
                          i2s_chan_handle_t* ret_rx_handle);
// Refused while the channel is enabled, as the driver refuses it.
esp_err_t i2s_del_channel(i2s_chan_handle_t handle);
// Refused with ESP_ERR_INVALID_STATE unless the channel is initialised and not running.
esp_err_t i2s_channel_enable(i2s_chan_handle_t handle);
// Refused with ESP_ERR_INVALID_STATE unless the channel is running.
esp_err_t i2s_channel_disable(i2s_chan_handle_t handle);

#ifdef __cplusplus
}
#endif
