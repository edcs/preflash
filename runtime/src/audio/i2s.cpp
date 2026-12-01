// I2S channels. Sound reaches the speaker through the codec device, which paces it at the
// rate it is opened with, so a channel only keeps the driver's states, for firmware that
// checks what each step returns.

#include <mutex>

#include "driver/i2s_std.h"

struct i2s_channel_obj_t {
  enum class State { kRegistered, kReady, kRunning };
  i2s_port_t port;
  i2s_dir_t dir;
  State state = State::kRegistered;
  i2s_std_config_t std = {};
};

namespace {

using State = i2s_channel_obj_t::State;

// Firmware may set channels up from more than one task.
std::mutex& lock() {
  static std::mutex* m = new std::mutex;
  return *m;
}

}  // namespace

extern "C" {

esp_err_t i2s_new_channel(const i2s_chan_config_t* chan_cfg, i2s_chan_handle_t* ret_tx_handle,
                          i2s_chan_handle_t* ret_rx_handle) {
  if (!chan_cfg || (!ret_tx_handle && !ret_rx_handle)) return ESP_ERR_INVALID_ARG;
  if (chan_cfg->id != I2S_NUM_0 && chan_cfg->id != I2S_NUM_1 && chan_cfg->id != I2S_NUM_AUTO)
    return ESP_ERR_INVALID_ARG;
  const i2s_port_t port = chan_cfg->id == I2S_NUM_AUTO ? I2S_NUM_0 : chan_cfg->id;
  // Freed by i2s_del_channel.
  if (ret_tx_handle) *ret_tx_handle = new i2s_channel_obj_t{port, I2S_DIR_TX};
  if (ret_rx_handle) *ret_rx_handle = new i2s_channel_obj_t{port, I2S_DIR_RX};
  return ESP_OK;
}

esp_err_t i2s_del_channel(i2s_chan_handle_t handle) {
  if (!handle) return ESP_ERR_INVALID_ARG;
  {
    std::lock_guard<std::mutex> hold(lock());
    if (handle->state == State::kRunning) return ESP_ERR_INVALID_STATE;
  }
  delete handle;
  return ESP_OK;
}

esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t handle, const i2s_std_config_t* std_cfg) {
  if (!handle || !std_cfg) return ESP_ERR_INVALID_ARG;
  std::lock_guard<std::mutex> hold(lock());
  if (handle->state != State::kRegistered) return ESP_ERR_INVALID_STATE;
  handle->std = *std_cfg;
  handle->state = State::kReady;
  return ESP_OK;
}

esp_err_t i2s_channel_enable(i2s_chan_handle_t handle) {
  if (!handle) return ESP_ERR_INVALID_ARG;
  std::lock_guard<std::mutex> hold(lock());
  if (handle->state != State::kReady) return ESP_ERR_INVALID_STATE;
  handle->state = State::kRunning;
  return ESP_OK;
}

esp_err_t i2s_channel_disable(i2s_chan_handle_t handle) {
  if (!handle) return ESP_ERR_INVALID_ARG;
  std::lock_guard<std::mutex> hold(lock());
  if (handle->state != State::kRunning) return ESP_ERR_INVALID_STATE;
  handle->state = State::kReady;
  return ESP_OK;
}

}  // extern "C"
