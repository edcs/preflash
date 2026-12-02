#pragma once

#include "esp_codec_dev_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct audio_codec_ctrl_if_t audio_codec_ctrl_if_t;

// Null in the interfaces Preflash hands out, as in audio_codec_if.h.
struct audio_codec_ctrl_if_t {
  int (*open)(const audio_codec_ctrl_if_t* ctrl, void* cfg, int cfg_size);
  bool (*is_open)(const audio_codec_ctrl_if_t* ctrl);
  int (*read_reg)(const audio_codec_ctrl_if_t* ctrl, int reg, int reg_len, void* data,
                  int data_len);
  int (*write_reg)(const audio_codec_ctrl_if_t* ctrl, int reg, int reg_len, void* data,
                   int data_len);
  int (*close)(const audio_codec_ctrl_if_t* ctrl);
};

int audio_codec_delete_ctrl_if(const audio_codec_ctrl_if_t* ctrl_if);

#ifdef __cplusplus
}
#endif
