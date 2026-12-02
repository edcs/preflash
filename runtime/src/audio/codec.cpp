#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "bsp/audio.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "preflash/audio.h"
#include "preflash/board.h"
#include "preflash/bus.h"
#include "preflash/fail.h"

namespace preflash {
namespace {

constexpr int kMaxQueuedMs = 100;
// A device that stops draining would hold the firmware's writer for ever, so it
// is given up on, and writes are counted like a headless run's.
constexpr auto kStallLimit = std::chrono::seconds(2);
constexpr auto kPoll = std::chrono::milliseconds(5);
// Sound with nowhere to go is paced against a deadline, as I2S DMA would play it: a
// write returns this far ahead of the end of its sound, so the firmware's work before
// the next write overlaps the sound instead of adding to it.
constexpr auto kPlayAhead = std::chrono::milliseconds(20);

struct Speaker {
  std::mutex lock;
  bool open = false;
  int channels = 0;
  int rate = 0;
  int volume = 100;
  bool sink_gone = false;
  // When the sound written so far, with nowhere to go, would finish playing.
  std::chrono::steady_clock::time_point play_until{};
  // Closers waiting for the lock. A write in the middle of pacing sees it and lets go.
  std::atomic<int> closers{0};
};

// The speaker and what hangs off it are never destroyed. The socket's connection threads
// are detached and can still be letting go of their taps while static destructors run
// at exit, and a destroyed mutex aborts the process.
Speaker& speaker() {
  static Speaker* s = new Speaker;
  return *s;
}

audio::Sink* g_sink = nullptr;  // under the speaker's lock
// under the speaker's lock
auto& g_taps = *new std::vector<std::pair<int, audio::Tap*>>;
int g_next_tap = 1;
std::mutex& g_request_mutex = *new std::mutex;
std::function<void()>& g_request = *new std::function<void()>;
bool g_requested = false;
std::atomic<size_t> g_frames{0};
// under the speaker's lock; empty members are steady_clock's
audio::Clock& g_clock = *new audio::Clock;

std::chrono::steady_clock::time_point clock_now() {
  return g_clock.now ? g_clock.now() : std::chrono::steady_clock::now();
}

// Waits until the sink has room. False if it never drains, or if the codec is
// being closed, which has no use for the sound.
bool wait_for_room(audio::Sink* sink, const std::atomic<int>& closers) {
  auto progress = std::chrono::steady_clock::now();
  int last = sink->queued_ms();
  while (last > kMaxQueuedMs) {
    if (closers > 0) return false;
    std::this_thread::sleep_for(kPoll);
    const int now = sink->queued_ms();
    if (now < last) progress = std::chrono::steady_clock::now();
    last = now;
    if (std::chrono::steady_clock::now() - progress > kStallLimit) return false;
  }
  return true;
}

// The amp is on when the board's pin is an output driven high. A board with no amp pin
// has nothing to switch, so its speaker is never muted. Read once per write.
bool amp_on() {
  const std::optional<int> bit = board().power_amp_bit;
  if (!bit) return true;
  const ExpanderPins pins = expander_pins();
  const uint32_t mask = 1u << *bit;
  return (pins.outputs & mask) && (pins.levels & mask);
}

}  // namespace

namespace audio {
void set_sink(Sink* sink) {
  Speaker& s = speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  g_sink = sink;
  // A new sink gets a fresh chance; only the one that failed is given up on.
  s.sink_gone = false;
  // Firmware may have opened the codec before the device was ready.
  if (sink && s.open) sink->start(s.rate, s.channels);
}

int add_tap(Tap* tap) {
  Speaker& s = speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  const int id = g_next_tap++;
  g_taps.emplace_back(id, tap);
  if (s.open) tap->format({s.rate, s.channels});
  return id;
}

void remove_tap(int id) {
  Speaker& s = speaker();
  // Taking the lock waits out any call in progress; taps are called under it.
  std::lock_guard<std::mutex> hold(s.lock);
  g_taps.erase(std::remove_if(g_taps.begin(), g_taps.end(),
                              [id](const auto& t) { return t.first == id; }),
               g_taps.end());
}

void clear_taps() {
  Speaker& s = speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  g_taps.clear();
}

size_t tap_count() {
  Speaker& s = speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  return g_taps.size();
}

void set_clock_for_test(Clock clock) {
  Speaker& s = speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  g_clock = std::move(clock);
}

void set_device_request(std::function<void()> request) {
  std::lock_guard<std::mutex> hold(g_request_mutex);
  g_request = std::move(request);
  g_requested = false;
}
}  // namespace audio

size_t audio_samples_written() { return g_frames; }

}  // namespace preflash

extern "C" {

esp_codec_dev_handle_t bsp_audio_codec_speaker_init(void) {
  esp_io_expander_handle_t expander = bsp_io_expander_init();
  esp_io_expander_set_dir(expander, BSP_POWER_AMP_IO, IO_EXPANDER_OUTPUT);
  esp_io_expander_set_level(expander, BSP_POWER_AMP_IO, true);
  return &preflash::speaker();
}

// The interfaces firmware builds a codec device from. Its calls only pass them on, so
// one of each is enough, and deleting one leaves it for the next.
const audio_codec_gpio_if_t* audio_codec_new_gpio(void) {
  static const audio_codec_gpio_if_t gpio = {};
  return &gpio;
}

const audio_codec_ctrl_if_t* audio_codec_new_i2c_ctrl(audio_codec_i2c_cfg_t* i2c_cfg) {
  static const audio_codec_ctrl_if_t ctrl = {};
  return i2c_cfg ? &ctrl : nullptr;
}

const audio_codec_data_if_t* audio_codec_new_i2s_data(audio_codec_i2s_cfg_t* i2s_cfg) {
  static const audio_codec_data_if_t data = {};
  return i2s_cfg ? &data : nullptr;
}

const audio_codec_if_t* es8311_codec_new(es8311_codec_cfg_t* codec_cfg) {
  static const audio_codec_if_t es8311 = {};
  if (!codec_cfg || !codec_cfg->ctrl_if) return nullptr;
  switch (codec_cfg->codec_mode) {
    case ESP_CODEC_DEV_WORK_MODE_DAC:
      return &es8311;
    case ESP_CODEC_DEV_WORK_MODE_ADC:
      preflash_unsupported("es8311_codec_new",
                           "ESP_CODEC_DEV_WORK_MODE_ADC: there is no microphone, only the speaker");
    case ESP_CODEC_DEV_WORK_MODE_BOTH:
      preflash_unsupported("es8311_codec_new",
                           "ESP_CODEC_DEV_WORK_MODE_BOTH: there is no microphone, only the speaker "
                           "(use ESP_CODEC_DEV_WORK_MODE_DAC)");
    default:
      preflash_unsupported("es8311_codec_new",
                           "only ESP_CODEC_DEV_WORK_MODE_DAC, the speaker, is modelled");
  }
}

int audio_codec_delete_gpio_if(const audio_codec_gpio_if_t* gpio_if) {
  return gpio_if ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_INVALID_ARG;
}

int audio_codec_delete_ctrl_if(const audio_codec_ctrl_if_t* ctrl_if) {
  return ctrl_if ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_INVALID_ARG;
}

int audio_codec_delete_data_if(const audio_codec_data_if_t* data_if) {
  return data_if ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_INVALID_ARG;
}

int audio_codec_delete_codec_if(const audio_codec_if_t* codec_if) {
  return codec_if ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_INVALID_ARG;
}

esp_codec_dev_handle_t esp_codec_dev_new(esp_codec_dev_cfg_t* codec_dev_cfg) {
  if (!codec_dev_cfg) return nullptr;
  switch (codec_dev_cfg->dev_type) {
    case ESP_CODEC_DEV_TYPE_OUT:
      // As the real library, a device needs somewhere to send its samples.
      if (!codec_dev_cfg->data_if) return nullptr;
      return &preflash::speaker();
    case ESP_CODEC_DEV_TYPE_IN:
      preflash_unsupported("esp_codec_dev_new",
                           "ESP_CODEC_DEV_TYPE_IN: there is no microphone, only the speaker");
    case ESP_CODEC_DEV_TYPE_IN_OUT:
      preflash_unsupported("esp_codec_dev_new",
                           "ESP_CODEC_DEV_TYPE_IN_OUT: there is no microphone, only the speaker "
                           "(use ESP_CODEC_DEV_TYPE_OUT)");
    default:
      preflash_unsupported("esp_codec_dev_new",
                           "only ESP_CODEC_DEV_TYPE_OUT, the speaker, is modelled");
  }
}

void esp_codec_dev_delete(esp_codec_dev_handle_t codec) {
  if (codec == &preflash::speaker()) esp_codec_dev_close(codec);
}

int esp_codec_dev_open(esp_codec_dev_handle_t codec, esp_codec_dev_sample_info_t* fs) {
  if (codec != &preflash::speaker() || !fs) return ESP_CODEC_DEV_INVALID_ARG;
  if (fs->bits_per_sample != 16 || fs->channel < 1 || fs->channel > 8 || fs->sample_rate == 0) {
    std::fprintf(stderr,
                 "preflash: audio format rejected: %d bits, %d channels, %u Hz (need 16 bits, "
                 "1 to 8 channels, a nonzero rate)\n",
                 static_cast<int>(fs->bits_per_sample), static_cast<int>(fs->channel),
                 static_cast<unsigned>(fs->sample_rate));
    return ESP_CODEC_DEV_INVALID_ARG;
  }
  preflash::Speaker& s = preflash::speaker();
  {
    std::lock_guard<std::mutex> hold(s.lock);
    s.open = true;
    s.sink_gone = false;  // each open gets a fresh chance at the device
    s.play_until = {};
    s.channels = fs->channel;
    s.rate = static_cast<int>(fs->sample_rate);
    if (preflash::g_sink) preflash::g_sink->start(s.rate, s.channels);
    for (auto& t : preflash::g_taps) t.second->format({s.rate, s.channels});
  }
  // Outside the lock: the device is only wished for here, and opened elsewhere.
  std::function<void()> ask;
  {
    std::lock_guard<std::mutex> hold(preflash::g_request_mutex);
    if (preflash::g_request && !preflash::g_requested) {
      preflash::g_requested = true;
      ask = preflash::g_request;
    }
  }
  if (ask) ask();
  return ESP_CODEC_DEV_OK;
}

int esp_codec_dev_close(esp_codec_dev_handle_t codec) {
  if (codec != &preflash::speaker()) return ESP_CODEC_DEV_INVALID_ARG;
  preflash::Speaker& s = preflash::speaker();
  // A write that is pacing holds the lock for up to a chunk of sound. Saying so first
  // lets it go, so that closing doesn't wait on the sound.
  ++s.closers;
  std::lock_guard<std::mutex> hold(s.lock);
  --s.closers;
  if (s.open)
    for (auto& t : preflash::g_taps) t.second->stop();
  s.open = false;
  s.play_until = {};
  return ESP_CODEC_DEV_OK;
}

int esp_codec_dev_set_out_vol(esp_codec_dev_handle_t codec, int volume) {
  if (codec != &preflash::speaker() || volume < 0 || volume > 100) return ESP_CODEC_DEV_INVALID_ARG;
  preflash::Speaker& s = preflash::speaker();
  std::lock_guard<std::mutex> hold(s.lock);
  s.volume = volume;
  return ESP_CODEC_DEV_OK;
}

int esp_codec_dev_write(esp_codec_dev_handle_t codec, void* data, int len) {
  if (codec != &preflash::speaker() || (!data && len > 0) || len < 0)
    return ESP_CODEC_DEV_INVALID_ARG;
  preflash::Speaker& s = preflash::speaker();
  std::unique_lock<std::mutex> hold(s.lock);
  if (!s.open) return ESP_CODEC_DEV_WRONG_STATE;
  const size_t frame_bytes = sizeof(int16_t) * static_cast<size_t>(s.channels);
  if (static_cast<size_t>(len) % frame_bytes != 0) return ESP_CODEC_DEV_INVALID_ARG;
  if (len == 0) return ESP_CODEC_DEV_OK;

  const size_t frames = static_cast<size_t>(len) / frame_bytes;
  size_t dropped = frames;
  const bool sinking = preflash::g_sink && !s.sink_gone;
  if (sinking || !preflash::g_taps.empty()) {
    // Volume is applied once, for the taps and the sink alike.
    std::vector<int16_t> scaled(static_cast<size_t>(len) / sizeof(int16_t));
    std::memcpy(scaled.data(), data, static_cast<size_t>(len));
    if (s.volume != 100)
      for (int16_t& v : scaled) v = static_cast<int16_t>(v * s.volume / 100);
    // With the amp off the speaker makes no sound, but the write still takes its time.
    if (!preflash::amp_on()) std::fill(scaled.begin(), scaled.end(), static_cast<int16_t>(0));
    for (auto& t : preflash::g_taps) t.second->samples(scaled.data(), frames);
    if (sinking) {
      // The room check only sees what is already queued, so one long write is fed in
      // pieces of about 100 ms; otherwise it would all go in at once and never pace.
      const size_t chunk_frames =
          std::max<size_t>(1, static_cast<size_t>(s.rate) * preflash::kMaxQueuedMs / 1000);
      const size_t chunk_bytes = chunk_frames * frame_bytes;
      const auto* bytes = reinterpret_cast<const uint8_t*>(scaled.data());
      for (size_t at = 0; at < static_cast<size_t>(len); at += chunk_bytes) {
        const size_t n = std::min(chunk_bytes, static_cast<size_t>(len) - at);
        if (s.closers > 0) {
          dropped = 0;  // closing: nothing is left to pace
          break;
        }
        if (!preflash::wait_for_room(preflash::g_sink, s.closers)) {
          if (s.closers > 0) {
            dropped = 0;  // closing: nothing is left to pace
            break;
          }
          std::fprintf(stderr, "preflash: the audio device stopped playing, so sound is dropped\n");
          s.sink_gone = true;
          break;
        }
        if (!preflash::g_sink->queue(bytes + at, n)) {
          std::fprintf(stderr, "preflash: the audio device refused sound, so it is dropped\n");
          s.sink_gone = true;
          break;
        }
        dropped -= n / frame_bytes;
      }
    }
  }
  preflash::g_frames += frames;
  if (dropped > 0) {
    // I2S takes sound at its sample rate. Firmware can time itself by the writes, so
    // sound with nowhere to go still takes as long as it would to play, counted from
    // when the sound before it ends, as the DMA would play it.
    const auto playing = std::chrono::microseconds(dropped * 1000000 / static_cast<size_t>(s.rate));
    const auto now = preflash::clock_now();
    s.play_until = std::max(now, s.play_until) + playing;
    const auto wake = s.play_until - preflash::kPlayAhead;
    auto sleep_until = preflash::g_clock.sleep_until;  // copied, as the lock is let go
    hold.unlock();
    if (sleep_until)
      sleep_until(wake);
    else
      std::this_thread::sleep_until(wake);
  }
  return ESP_CODEC_DEV_OK;
}

}  // extern "C"
