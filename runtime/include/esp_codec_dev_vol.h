#pragma once

#include "esp_codec_dev_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int vol;
  float db_value;
} esp_codec_dev_vol_map_t;

typedef struct {
  esp_codec_dev_vol_map_t min_vol;
  esp_codec_dev_vol_map_t max_vol;
} esp_codec_dev_vol_range_t;

typedef struct {
  esp_codec_dev_vol_map_t* vol_map;
  int count;
} esp_codec_dev_vol_curve_t;

// Kept for the codec configs that carry it. Volume is applied as a straight scale.
typedef struct {
  float pa_voltage;
  float codec_dac_voltage;
  float pa_gain;
} esp_codec_dev_hw_gain_t;

#ifdef __cplusplus
}
#endif
