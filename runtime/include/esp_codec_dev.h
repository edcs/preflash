#pragma once

#include <stdint.h>

#include "audio_codec_data_if.h"
#include "audio_codec_if.h"
#include "esp_codec_dev_types.h"
#include "esp_codec_dev_vol.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  esp_codec_dev_type_t dev_type;
  const audio_codec_if_t* codec_if;
  const audio_codec_data_if_t* data_if;
} esp_codec_dev_cfg_t;

// There is one speaker. The board package's and a hand-built chain's are the same handle.
typedef void* esp_codec_dev_handle_t;

// An output device gives the speaker; an input device stops the simulator, which has no
// microphone. Null if there is no configuration.
esp_codec_dev_handle_t esp_codec_dev_new(esp_codec_dev_cfg_t* codec_dev_cfg);
int esp_codec_dev_open(esp_codec_dev_handle_t codec, esp_codec_dev_sample_info_t* fs);
int esp_codec_dev_close(esp_codec_dev_handle_t codec);
int esp_codec_dev_write(esp_codec_dev_handle_t codec, void* data, int len);
int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t codec, int volume);
// Closes the speaker. The handle still works, as the speaker outlives it.
void esp_codec_dev_delete(esp_codec_dev_handle_t codec);

#ifdef __cplusplus
}
#endif
