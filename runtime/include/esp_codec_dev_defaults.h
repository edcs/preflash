#pragma once

// The component includes each codec's header when its Kconfig option is on. The ES8311,
// on by default, is the only one Preflash has.

#include "audio_codec_ctrl_if.h"
#include "audio_codec_data_if.h"
#include "audio_codec_gpio_if.h"
#include "audio_codec_if.h"
#include "es8311_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint8_t port;
  uint8_t addr;
  void* bus_handle;
} audio_codec_i2c_cfg_t;

typedef struct {
  uint8_t port;
  void* rx_handle;
  void* tx_handle;
  int clk_src;
} audio_codec_i2s_cfg_t;

typedef struct {
  uint8_t spi_port;
  int16_t cs_pin;
  int clock_speed;
} audio_codec_spi_cfg_t;

// Each hands back an interface to pass on to the codec and the codec device. The
// settings are kept but not checked: the bus and channel named needn't exist.
const audio_codec_gpio_if_t* audio_codec_new_gpio(void);
const audio_codec_ctrl_if_t* audio_codec_new_i2c_ctrl(audio_codec_i2c_cfg_t* i2c_cfg);
const audio_codec_data_if_t* audio_codec_new_i2s_data(audio_codec_i2s_cfg_t* i2s_cfg);

#ifdef __cplusplus
}
#endif
