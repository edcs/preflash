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

// Which directions of each port have a channel, as the driver keeps them: one TX and one
// RX per port. Guarded by lock().
bool g_taken[2][2] = {};

bool& taken(i2s_port_t port, i2s_dir_t dir) {
  return g_taken[port][dir == I2S_DIR_TX ? 0 : 1];
}

bool port_free(i2s_port_t port, bool tx, bool rx) {
  return !(tx && taken(port, I2S_DIR_TX)) && !(rx && taken(port, I2S_DIR_RX));
}

}  // namespace

extern "C" {

esp_err_t i2s_new_channel(const i2s_chan_config_t* chan_cfg, i2s_chan_handle_t* ret_tx_handle,
                          i2s_chan_handle_t* ret_rx_handle) {
  if (!chan_cfg || (!ret_tx_handle && !ret_rx_handle)) return ESP_ERR_INVALID_ARG;
  if (chan_cfg->id != I2S_NUM_0 && chan_cfg->id != I2S_NUM_1 && chan_cfg->id != I2S_NUM_AUTO)
    return ESP_ERR_INVALID_ARG;
  const bool tx = ret_tx_handle != nullptr;
  const bool rx = ret_rx_handle != nullptr;
  std::lock_guard<std::mutex> hold(lock());
  // A named port must have the asked-for directions free; AUTO takes the first that does.
  i2s_port_t port = chan_cfg->id;
  if (port == I2S_NUM_AUTO) port = port_free(I2S_NUM_0, tx, rx) ? I2S_NUM_0 : I2S_NUM_1;
  if (!port_free(port, tx, rx)) return ESP_ERR_NOT_FOUND;
  // Freed by i2s_del_channel.
  if (tx) {
    *ret_tx_handle = new i2s_channel_obj_t{port, I2S_DIR_TX};
    taken(port, I2S_DIR_TX) = true;
  }
  if (rx) {
    *ret_rx_handle = new i2s_channel_obj_t{port, I2S_DIR_RX};
    taken(port, I2S_DIR_RX) = true;
  }
  return ESP_OK;
}

esp_err_t i2s_del_channel(i2s_chan_handle_t handle) {
  if (!handle) return ESP_ERR_INVALID_ARG;
  {
    std::lock_guard<std::mutex> hold(lock());
    if (handle->state == State::kRunning) return ESP_ERR_INVALID_STATE;
    taken(handle->port, handle->dir) = false;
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
