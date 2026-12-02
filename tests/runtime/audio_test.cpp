#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "bsp/audio.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "fake_clock.h"
#include "preflash/audio.h"
#include "preflash/bus.h"

namespace {

class FakeSink : public preflash::audio::Sink {
 public:
  void start(int r, int c) override {
    rate = r;
    channels = c;
  }
  bool queue(const void* data, size_t n) override {
    ++queues;
    if (fail_queue || (fail_at_queue && queues == fail_at_queue)) return false;
    bytes += n;
    const auto* p = static_cast<const int16_t*>(data);
    last.assign(p, p + n / sizeof(int16_t));
    if (drain_on_queue) waiting += 250;  // each piece lands on a busy device
    return true;
  }
  int queued_ms() override {
    ++polls;
    const int shown = waiting;
    waiting = waiting > 100 ? waiting - 100 : 0;  // each look finds it drained a little
    return shown;
  }
  int rate = 0, channels = 0, waiting = 0, queues = 0, fail_at_queue = 0;
  std::atomic<int> polls{0};
  bool fail_queue = false, drain_on_queue = false;
  size_t bytes = 0;
  std::vector<int16_t> last;
};

class FakeTap : public preflash::audio::Tap {
 public:
  void format(preflash::audio::TapFormat f) override {
    formats.push_back(f);
    events.push_back('f');
  }
  void samples(const int16_t* data, size_t frames) override {
    writes.emplace_back(data, data + frames * (formats.empty() ? 1 : formats.back().channels));
    events.push_back('s');
  }
  void stop() override {
    ++stops;
    events.push_back('x');
  }
  std::vector<preflash::audio::TapFormat> formats;
  std::vector<std::vector<int16_t>> writes;
  int stops = 0;
  std::string events;
};

// A write with nowhere to send its sound returns this much before that sound would
// finish playing, as a write to I2S returns once its DMA has the samples.
constexpr auto kPlayAhead = std::chrono::milliseconds(20);

esp_codec_dev_sample_info_t mono(uint32_t rate) {
  esp_codec_dev_sample_info_t fs = {};
  fs.sample_rate = rate;
  fs.channel = 1;
  fs.bits_per_sample = 16;
  return fs;
}

class Codec : public testing::Test {
 protected:
  void SetUp() override {
    preflash::audio::set_sink(nullptr);
    preflash::audio::set_device_request({});
  }
  // A test that fails an ASSERT returns before its remove_tap, and its tap, which lived
  // on its stack, must not hear the next test's writes.
  void TearDown() override {
    preflash::audio::clear_taps();
    preflash::audio::set_clock_for_test({});
    esp_codec_dev_close(speaker_);
    preflash::audio::set_sink(nullptr);
    preflash::audio::set_device_request({});
  }
  // Paces sound with nowhere to go by fake_, which TearDown takes out again.
  void use_fake_clock() { preflash::audio::set_clock_for_test(fake_.clock()); }
  esp_codec_dev_handle_t speaker_ = bsp_audio_codec_speaker_init();
  FakeClock fake_;
};

}  // namespace

TEST_F(Codec, WriteCountsSamplesAndMatchesOpenRate) {
  FakeSink sink;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.rate, 16000);
  EXPECT_EQ(sink.channels, 1);

  int16_t pcm[320] = {};
  const size_t before = preflash::audio_samples_written();
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  EXPECT_EQ(preflash::audio_samples_written() - before, 320u);
  EXPECT_EQ(sink.bytes, sizeof(pcm));
}

TEST_F(Codec, VolumeScalesWhatIsPlayed) {
  FakeSink sink;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_set_out_vol(speaker_, 50), ESP_CODEC_DEV_OK);
  int16_t pcm[2] = {1000, -1000};
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.last, (std::vector<int16_t>{500, -500}));
  EXPECT_EQ(esp_codec_dev_set_out_vol(speaker_, 101), ESP_CODEC_DEV_INVALID_ARG);
  ASSERT_EQ(esp_codec_dev_set_out_vol(speaker_, 100), ESP_CODEC_DEV_OK);
}

TEST_F(Codec, WriteWaitsWhileMoreThan100msIsQueued) {
  FakeSink sink;
  sink.waiting = 350;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  int16_t pcm[16] = {};
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  EXPECT_GE(sink.polls, 3);  // 350, 250, 150 are over the limit; 50 is not
  EXPECT_EQ(sink.bytes, sizeof(pcm));
}

TEST_F(Codec, LongWriteIsFedInPiecesSoItPaces) {
  FakeSink sink;
  sink.drain_on_queue = true;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(16000 * 2);  // two seconds
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.bytes, pcm.size() * 2);
  EXPECT_GE(sink.queues, 20);
  EXPECT_GT(sink.polls, sink.queues);  // it waited for room between pieces
}

TEST_F(Codec, SinkThatRefusesSoundIsAbandoned) {
  FakeSink sink;
  sink.fail_queue = true;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(16000);
  const size_t before = preflash::audio_samples_written();
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.queues, 1);  // not tried again
  EXPECT_EQ(preflash::audio_samples_written() - before, 32000u);
}

TEST_F(Codec, ReopeningGivesTheDeviceAFreshChance) {
  FakeSink sink;
  sink.fail_queue = true;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(160);
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  ASSERT_EQ(sink.queues, 1);
  ASSERT_EQ(esp_codec_dev_close(speaker_), ESP_CODEC_DEV_OK);

  sink.fail_queue = false;
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.queues, 2);
  EXPECT_EQ(sink.bytes, pcm.size() * 2);
}

TEST_F(Codec, CloseDoesNotWaitOutAWriteThatIsPacing) {
  FakeSink sink;
  sink.waiting = 1'000'000'000;  // never drains enough to have room
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::thread writer([&] {
    int16_t pcm[160] = {};
    esp_codec_dev_write(speaker_, pcm, sizeof(pcm));
  });
  while (sink.polls < 3) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(esp_codec_dev_close(speaker_), ESP_CODEC_DEV_OK);
  // A close that waited out the write would wait for a sink that never drains, so it
  // would not return at all. The limit only has to be far under that, which keeps a
  // loaded machine from tripping it.
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
  writer.join();
}

TEST_F(Codec, DeviceIsAskedForOnTheFirstOpenOnly) {
  std::atomic<int> asked{0};
  preflash::audio::set_device_request([&] { ++asked; });
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  EXPECT_EQ(asked, 1);
  ASSERT_EQ(esp_codec_dev_close(speaker_), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  EXPECT_EQ(asked, 1);
}

TEST_F(Codec, DeviceThatArrivesAfterOpenPlaysFromThenOn) {
  FakeSink sink;
  std::atomic<int> asked{0};
  preflash::audio::set_device_request([&] { ++asked; });
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(asked, 1);

  // Until the device arrives, sound is dropped and still takes its time.
  std::vector<int16_t> pcm(1600);  // 100 ms
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100) - kPlayAhead);
  EXPECT_EQ(sink.queues, 0);

  preflash::audio::set_sink(&sink);
  EXPECT_EQ(sink.rate, 16000) << "started with the format that is open";
  EXPECT_EQ(sink.channels, 1);
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.bytes, pcm.size() * 2);
}

TEST_F(Codec, WriteBeforeOpenFails) {
  int16_t pcm[16] = {};
  const size_t before = preflash::audio_samples_written();
  EXPECT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_WRONG_STATE);
  EXPECT_EQ(preflash::audio_samples_written(), before);
}

TEST_F(Codec, HeadlessAcceptsAudioAndPlaysNothing) {
  use_fake_clock();
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  int16_t pcm[160] = {};  // 10 ms
  const size_t before = preflash::audio_samples_written();
  const auto start = fake_.now;
  for (int i = 0; i < 20; ++i)
    ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  EXPECT_EQ(preflash::audio_samples_written() - before, 3200u);
  // Each write waits until the play-ahead before its own 10 ms would end, so the writes
  // take the sound's 200 ms, less the play-ahead the last one returns early by.
  std::vector<long long> deadlines;
  for (int k = 1; k <= 20; ++k) deadlines.push_back(k * 10'000 - 20'000);
  EXPECT_EQ(fake_.wakes_after(start), deadlines);
  EXPECT_EQ(fake_.now - start, std::chrono::milliseconds(200) - kPlayAhead);
}

TEST_F(Codec, DroppedSoundTakesAsLongAsItWouldToPlay) {
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(1600);  // 100 ms
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_GE(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(100) - kPlayAhead);
}

// Firmware does work between writes, as a real decoder does. On hardware the I2S DMA
// plays the last write meanwhile, so that work costs no time on the sound's clock;
// headless, the writes keep pace with a deadline rather than each sleeping its own
// length, so the work and the sleeps' overshoot don't add up to less than real time.
TEST_F(Codec, HeadlessWritesKeepRealTimeDespiteWorkBetween) {
  use_fake_clock();
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(320);  // 20 ms
  constexpr int kWrites = 100;    // 2 s of sound
  const auto start = fake_.now;
  for (int i = 0; i < kWrites; ++i) {
    ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
    fake_.advance(std::chrono::milliseconds(3));  // the firmware's work
  }
  // The k'th write waits until its sound would end, less the play-ahead. The work falls
  // inside the sound already playing, so it never pushes a deadline later; a write that
  // slept its own length after the work would end 99 * 3 ms late.
  std::vector<long long> deadlines;
  for (int k = 1; k <= kWrites; ++k) deadlines.push_back(k * 20'000 - 20'000);
  EXPECT_EQ(fake_.wakes_after(start), deadlines);
  // The last write returns the play-ahead before the sound ends, at real time.
  ASSERT_FALSE(fake_.wakes.empty());
  EXPECT_EQ(fake_.wakes.back() + kPlayAhead - start, std::chrono::milliseconds(2000));
}

TEST_F(Codec, SinkFailingMidWriteOnlyPacesWhatItDropped) {
  use_fake_clock();
  FakeSink sink;
  sink.fail_at_queue = 10;
  preflash::audio::set_sink(&sink);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(16000);  // one second, of which the sink takes 900 ms
  const auto start = fake_.now;
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.bytes, 9u * 1600 * 2);
  // Only the 100 ms the sink never took is waited out, less the play-ahead.
  EXPECT_EQ(fake_.wakes_after(start), (std::vector<long long>{100'000 - 20'000}));
}

TEST_F(Codec, RejectsFormatsItCannotPlay) {
  esp_codec_dev_sample_info_t fs = mono(16000);
  fs.bits_per_sample = 24;
  EXPECT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_INVALID_ARG);
}

TEST_F(Codec, TapSeesOpenWritesAndClose) {
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  EXPECT_TRUE(tap.events.empty());  // codec is closed
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(tap.formats.size(), 1u);
  EXPECT_EQ(tap.formats[0].rate, 16000);
  EXPECT_EQ(tap.formats[0].channels, 1);
  int16_t pcm[4] = {1, -2, 3, -4};
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  ASSERT_EQ(tap.writes.size(), 1u);
  EXPECT_EQ(tap.writes[0], (std::vector<int16_t>{1, -2, 3, -4}));
  ASSERT_EQ(esp_codec_dev_close(speaker_), ESP_CODEC_DEV_OK);
  EXPECT_EQ(tap.stops, 1);
  EXPECT_EQ(tap.events, "fsx");
  preflash::audio::remove_tap(id);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  EXPECT_EQ(tap.events, "fsx");  // removed taps hear nothing
}

TEST_F(Codec, TapCarriesVolume) {
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_set_out_vol(speaker_, 50), ESP_CODEC_DEV_OK);
  int16_t pcm[2] = {1000, -1000};
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_set_out_vol(speaker_, 100), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm, sizeof(pcm)), ESP_CODEC_DEV_OK);
  ASSERT_EQ(tap.writes.size(), 2u);
  EXPECT_EQ(tap.writes[0], (std::vector<int16_t>{500, -500}));
  EXPECT_EQ(tap.writes[1], (std::vector<int16_t>{1000, -1000}));
  preflash::audio::remove_tap(id);
}

TEST_F(Codec, TapAddedWhileOpenGetsTheFormat) {
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  ASSERT_EQ(tap.formats.size(), 1u);
  EXPECT_EQ(tap.formats[0].rate, 16000);
  EXPECT_EQ(tap.formats[0].channels, 1);
  preflash::audio::remove_tap(id);
}

TEST_F(Codec, TapDoesNotChangePacing) {
  use_fake_clock();
  auto fs = mono(16000);
  std::vector<int16_t> pcm(1600);  // 100 ms
  // The wakes one write asks for, counted from when it started. Each run opens the
  // codec afresh, so neither starts behind the other's deadline.
  auto paced = [&] {
    EXPECT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
    const auto start = fake_.now;
    const size_t first = fake_.wakes.size();
    EXPECT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
    EXPECT_EQ(esp_codec_dev_close(speaker_), ESP_CODEC_DEV_OK);
    return fake_.wakes_after(start, first);
  };
  const auto without = paced();
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  const auto with = paced();
  preflash::audio::remove_tap(id);
  EXPECT_EQ(without, (std::vector<long long>{100'000 - 20'000}));  // less the play-ahead
  EXPECT_EQ(with, without);
  EXPECT_EQ(tap.writes.size(), 1u);
}

TEST_F(Codec, TapWithASinkStillQueues) {
  FakeSink sink;
  sink.drain_on_queue = true;
  preflash::audio::set_sink(&sink);
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = mono(16000);
  ASSERT_EQ(esp_codec_dev_open(speaker_, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_set_out_vol(speaker_, 50), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(16000 * 2, 1000);  // two seconds
  ASSERT_EQ(esp_codec_dev_write(speaker_, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(sink.bytes, pcm.size() * 2);
  EXPECT_GE(sink.queues, 20);
  EXPECT_GT(sink.polls, sink.queues);
  ASSERT_EQ(tap.writes.size(), 1u);  // the tap sees the write once, whole
  EXPECT_EQ(tap.writes[0].size(), pcm.size());
  EXPECT_EQ(tap.writes[0][0], 500);
  preflash::audio::remove_tap(id);
}

namespace {

// Firmware that doesn't use the board package builds the speaker itself, from an I2S
// channel up through the ES8311's driver, as esp_codec_dev's examples do.
class Audio : public testing::Test {
 protected:
  void SetUp() override {
    preflash::expander_power_on();  // every pin an input: the amp is off
    preflash::audio::set_sink(nullptr);
    preflash::audio::set_device_request({});
  }
  void TearDown() override {
    preflash::audio::clear_taps();
    preflash::audio::set_clock_for_test({});
    if (speaker_) esp_codec_dev_close(speaker_);
    if (tx_) {
      i2s_channel_disable(tx_);
      i2s_del_channel(tx_);
    }
    preflash::audio::set_sink(nullptr);
    preflash::audio::set_device_request({});
  }

  // The chain, built as firmware would build it, ending in the codec device.
  esp_codec_dev_handle_t build_chain() {
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    EXPECT_EQ(i2s_new_channel(&chan_cfg, &tx_, nullptr), ESP_OK);
    EXPECT_NE(tx_, nullptr);

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(44100),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = GPIO_NUM_5,
                .bclk = GPIO_NUM_16,
                .ws = GPIO_NUM_7,
                .dout = GPIO_NUM_6,
                .din = I2S_GPIO_UNUSED,
                .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
            },
    };
    EXPECT_EQ(i2s_channel_init_std_mode(tx_, &std_cfg), ESP_OK);
    EXPECT_EQ(i2s_channel_enable(tx_), ESP_OK);

    audio_codec_i2s_cfg_t i2s_cfg = {};
    i2s_cfg.port = I2S_NUM_0;
    i2s_cfg.tx_handle = tx_;
    const audio_codec_data_if_t* data_if = audio_codec_new_i2s_data(&i2s_cfg);
    EXPECT_NE(data_if, nullptr);

    audio_codec_i2c_cfg_t i2c_cfg = {};
    i2c_cfg.port = 0;
    i2c_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;
    const audio_codec_ctrl_if_t* ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    EXPECT_NE(ctrl_if, nullptr);
    const audio_codec_gpio_if_t* gpio_if = audio_codec_new_gpio();
    EXPECT_NE(gpio_if, nullptr);

    es8311_codec_cfg_t es_cfg = {};
    es_cfg.ctrl_if = ctrl_if;
    es_cfg.gpio_if = gpio_if;
    es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es_cfg.pa_pin = -1;
    es_cfg.use_mclk = true;
    es_cfg.hw_gain = {3.3, 3.3};
    const audio_codec_if_t* codec_if = es8311_codec_new(&es_cfg);
    EXPECT_NE(codec_if, nullptr);

    esp_codec_dev_cfg_t dev_cfg = {};
    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_OUT;
    dev_cfg.codec_if = codec_if;
    dev_cfg.data_if = data_if;
    speaker_ = esp_codec_dev_new(&dev_cfg);
    return speaker_;
  }

  static esp_codec_dev_sample_info_t stereo_44k() {
    esp_codec_dev_sample_info_t fs = {};
    fs.bits_per_sample = 16;
    fs.channel = 2;
    fs.sample_rate = 44100;
    return fs;
  }

  // Writes one non-zero 10 ms block and returns what the tap heard of it.
  std::vector<int16_t> hear_block(esp_codec_dev_handle_t codec, FakeTap& tap) {
    std::vector<int16_t> pcm(441 * 2);
    for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>(i + 1);
    const size_t before = tap.writes.size();
    EXPECT_EQ(esp_codec_dev_write(codec, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
    EXPECT_EQ(tap.writes.size(), before + 1);
    heard_ = tap.writes.empty() ? std::vector<int16_t>{} : tap.writes.back();
    sent_ = pcm;
    return heard_;
  }
  void amp(bool on) {
    esp_io_expander_handle_t io = bsp_io_expander_init();
    ASSERT_EQ(esp_io_expander_set_dir(io, BSP_POWER_AMP_IO, IO_EXPANDER_OUTPUT), ESP_OK);
    ASSERT_EQ(esp_io_expander_set_level(io, BSP_POWER_AMP_IO, on), ESP_OK);
  }

  std::vector<int16_t> heard_, sent_;
  i2s_chan_handle_t tx_ = nullptr;
  esp_codec_dev_handle_t speaker_ = nullptr;
  FakeClock fake_;
};

}  // namespace

TEST_F(Audio, AHandBuiltChainReachesTheSpeaker) {
  esp_codec_dev_handle_t codec = build_chain();
  ASSERT_NE(codec, nullptr);
  EXPECT_EQ(codec, bsp_audio_codec_speaker_init()) << "the one speaker";

  preflash::audio::set_clock_for_test(fake_.clock());
  ASSERT_EQ(bsp_audio_poweramp_enable(true), ESP_OK);
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_set_out_vol(codec, 100), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(441 * 2);  // 10 ms of stereo
  for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>(i);
  ASSERT_EQ(esp_codec_dev_write(codec, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);

  ASSERT_EQ(tap.formats.size(), 1u);
  EXPECT_EQ(tap.formats[0].rate, 44100);
  EXPECT_EQ(tap.formats[0].channels, 2);
  ASSERT_EQ(tap.writes.size(), 1u);
  EXPECT_EQ(tap.writes[0], pcm);
  preflash::audio::remove_tap(id);
}

TEST_F(Audio, SilentUntilTheAmpIsOn) {
  esp_codec_dev_handle_t codec = build_chain();
  ASSERT_NE(codec, nullptr);
  preflash::audio::set_clock_for_test(fake_.clock());
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, std::vector<int16_t>(sent_.size(), 0));
  amp(true);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, sent_);
  preflash::audio::remove_tap(id);
}

TEST_F(Audio, AmpTurnedOffMutesAgain) {
  esp_codec_dev_handle_t codec = build_chain();
  preflash::audio::set_clock_for_test(fake_.clock());
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  amp(true);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, sent_);
  amp(false);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, std::vector<int16_t>(sent_.size(), 0));
  preflash::audio::remove_tap(id);
}

TEST_F(Audio, AMutedWriteStillCountsAndPaces) {
  esp_codec_dev_handle_t codec = build_chain();
  preflash::audio::set_clock_for_test(fake_.clock());
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(441 * 2, 1000);
  const size_t before = preflash::audio_samples_written();
  const auto start = fake_.now;
  for (int i = 0; i < 100; ++i)  // 1 s of sound
    ASSERT_EQ(esp_codec_dev_write(codec, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
  EXPECT_EQ(preflash::audio_samples_written() - before, 44100u);
  EXPECT_EQ(fake_.now - start, std::chrono::seconds(1) - kPlayAhead);
}

TEST_F(Audio, AnAmpPinLeftAsAnInputStaysMuted) {
  esp_codec_dev_handle_t codec = build_chain();
  preflash::audio::set_clock_for_test(fake_.clock());
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  // The level is high, but the pin was never made an output.
  preflash::expander_set_levels(BSP_POWER_AMP_IO, BSP_POWER_AMP_IO);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, std::vector<int16_t>(sent_.size(), 0));
  preflash::audio::remove_tap(id);
}

// The board loads once per process, so this runs in a process of its own, which rewrites
// its own copy of the suite's board file to name no amp.
TEST_F(Audio, ABoardWithNoAmpIsNeverMuted) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        const char* path = std::getenv("PREFLASH_BOARD");
        std::ofstream(path) << R"({"name": "Test", "display": {"width": 16, "height": 8},
                                   "i2c": [], "audio_codec": "none",
                                   "backlight": {"pin": 4, "active_low": true}})";
        FakeTap tap;
        preflash::audio::add_tap(&tap);
        auto fs = stereo_44k();
        esp_codec_dev_handle_t codec = build_chain();
        if (!codec) _exit(1);
        preflash::audio::set_clock_for_test(fake_.clock());
        if (esp_codec_dev_open(codec, &fs) != ESP_CODEC_DEV_OK) _exit(2);
        hear_block(codec, tap);
        _exit(heard_ == sent_ ? 0 : 3);
      },
      testing::ExitedWithCode(0), "");
  GTEST_FLAG_SET(death_test_style, "fast");
}

TEST_F(Audio, TheBspHelperStillSounds) {
  esp_codec_dev_handle_t codec = bsp_audio_codec_speaker_init();
  speaker_ = codec;
  preflash::audio::set_clock_for_test(fake_.clock());
  FakeTap tap;
  const int id = preflash::audio::add_tap(&tap);
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  hear_block(codec, tap);
  EXPECT_EQ(heard_, sent_);
  preflash::audio::remove_tap(id);
}

TEST_F(Audio, HandBuiltWritesArePacedAtTheI2sRate) {
  esp_codec_dev_handle_t codec = build_chain();
  ASSERT_NE(codec, nullptr);
  preflash::audio::set_clock_for_test(fake_.clock());
  auto fs = stereo_44k();
  ASSERT_EQ(esp_codec_dev_open(codec, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(441 * 2);  // 10 ms
  constexpr int kWrites = 100;        // 1 s of sound
  const auto start = fake_.now;
  for (int i = 0; i < kWrites; ++i)
    ASSERT_EQ(esp_codec_dev_write(codec, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
  std::vector<long long> deadlines;
  for (int k = 1; k <= kWrites; ++k) deadlines.push_back(k * 10'000 - 20'000);
  EXPECT_EQ(fake_.wakes_after(start), deadlines);
  EXPECT_EQ(fake_.now - start, std::chrono::seconds(1) - kPlayAhead);
}

TEST_F(Audio, EnablingAnUninitialisedChannelIsRefused) {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ASSERT_EQ(i2s_new_channel(&chan_cfg, &tx_, nullptr), ESP_OK);
  EXPECT_EQ(i2s_channel_enable(tx_), ESP_ERR_INVALID_STATE);
  EXPECT_EQ(i2s_channel_disable(tx_), ESP_ERR_INVALID_STATE) << "never started";
}

TEST_F(Audio, NewChannelGivesAHandleForEachDirectionAskedFor) {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  i2s_chan_handle_t rx = nullptr;
  ASSERT_EQ(i2s_new_channel(&chan_cfg, &tx_, &rx), ESP_OK);
  EXPECT_NE(tx_, nullptr);
  EXPECT_NE(rx, nullptr);
  EXPECT_NE(tx_, rx);
  EXPECT_EQ(i2s_del_channel(rx), ESP_OK);
  EXPECT_EQ(i2s_new_channel(&chan_cfg, nullptr, nullptr), ESP_ERR_INVALID_ARG);
}

TEST_F(Audio, EachDirectionOfAPortTakesOneChannel) {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  ASSERT_EQ(i2s_new_channel(&chan_cfg, &tx_, nullptr), ESP_OK);
  i2s_chan_handle_t second = nullptr;
  EXPECT_EQ(i2s_new_channel(&chan_cfg, &second, nullptr), ESP_ERR_NOT_FOUND);
  EXPECT_EQ(second, nullptr);

  i2s_chan_handle_t rx = nullptr;
  ASSERT_EQ(i2s_new_channel(&chan_cfg, nullptr, &rx), ESP_OK) << "RX is still free";
  EXPECT_EQ(i2s_del_channel(rx), ESP_OK);

  chan_cfg.id = I2S_NUM_AUTO;
  ASSERT_EQ(i2s_new_channel(&chan_cfg, &second, nullptr), ESP_OK) << "AUTO moves to port 1";
  i2s_chan_handle_t third = nullptr;
  EXPECT_EQ(i2s_new_channel(&chan_cfg, &third, nullptr), ESP_ERR_NOT_FOUND);
  EXPECT_EQ(i2s_del_channel(second), ESP_OK);

  EXPECT_EQ(i2s_del_channel(tx_), ESP_OK);
  chan_cfg.id = I2S_NUM_0;
  EXPECT_EQ(i2s_new_channel(&chan_cfg, &tx_, nullptr), ESP_OK) << "deleting frees the slot";
}

TEST_F(Audio, AnOutputDeviceNeedsADataInterface) {
  esp_codec_dev_cfg_t dev_cfg = {};
  dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_OUT;
  EXPECT_EQ(esp_codec_dev_new(&dev_cfg), nullptr);
}

TEST_F(Audio, ARunningChannelCannotBeDeleted) {
  build_chain();
  EXPECT_EQ(i2s_del_channel(tx_), ESP_ERR_INVALID_STATE);
  EXPECT_EQ(i2s_channel_init_std_mode(tx_, nullptr), ESP_ERR_INVALID_ARG);
}

TEST_F(Audio, AnInputCodecIsUnsupported) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  audio_codec_i2c_cfg_t i2c_cfg = {};
  i2c_cfg.addr = ES8311_CODEC_DEFAULT_ADDR;
  es8311_codec_cfg_t es_cfg = {};
  es_cfg.ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
  es_cfg.gpio_if = audio_codec_new_gpio();
  es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_ADC;
  EXPECT_DEATH(es8311_codec_new(&es_cfg), "ESP_CODEC_DEV_WORK_MODE_ADC");
  es_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
  EXPECT_DEATH(es8311_codec_new(&es_cfg), "ESP_CODEC_DEV_WORK_MODE_BOTH");

  esp_codec_dev_cfg_t dev_cfg = {};
  dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
  EXPECT_DEATH(esp_codec_dev_new(&dev_cfg), "ESP_CODEC_DEV_TYPE_IN");
}

TEST(Expander, SetThenGetLevel) {
  esp_io_expander_handle_t io = bsp_io_expander_init();
  ASSERT_EQ(esp_io_expander_set_dir(io, IO_EXPANDER_PIN_NUM_3, IO_EXPANDER_OUTPUT), ESP_OK);
  ASSERT_EQ(esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_3, 1), ESP_OK);
  uint32_t level = 0;
  ASSERT_EQ(esp_io_expander_get_level(io, IO_EXPANDER_PIN_NUM_3, &level), ESP_OK);
  EXPECT_NE(level, 0u);
  ASSERT_EQ(esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_3, 0), ESP_OK);
  ASSERT_EQ(esp_io_expander_get_level(io, IO_EXPANDER_PIN_NUM_3, &level), ESP_OK);
  EXPECT_EQ(level, 0u);
}

TEST(Expander, SettingAnInputFails) {
  esp_io_expander_handle_t io = bsp_io_expander_init();
  ASSERT_EQ(esp_io_expander_set_dir(io, IO_EXPANDER_PIN_NUM_5, IO_EXPANDER_INPUT), ESP_OK);
  EXPECT_EQ(esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_5, 1), ESP_ERR_INVALID_STATE);
}

TEST(Expander, UnknownDirectionIsRejectedAndChangesNothing) {
  esp_io_expander_handle_t io = bsp_io_expander_init();
  ASSERT_EQ(esp_io_expander_set_dir(io, IO_EXPANDER_PIN_NUM_6, IO_EXPANDER_OUTPUT), ESP_OK);
  EXPECT_EQ(esp_io_expander_set_dir(io, IO_EXPANDER_PIN_NUM_6, static_cast<esp_io_expander_dir_t>(7)),
            ESP_ERR_INVALID_ARG);
  EXPECT_EQ(esp_io_expander_set_level(io, IO_EXPANDER_PIN_NUM_6, 1), ESP_OK);
}

TEST(Expander, SpeakerInitSwitchesTheAmpOn) {
  bsp_audio_codec_speaker_init();
  uint32_t level = 0;
  ASSERT_EQ(esp_io_expander_get_level(bsp_io_expander_init(), BSP_POWER_AMP_IO, &level), ESP_OK);
  EXPECT_NE(level, 0u);
  ASSERT_EQ(bsp_audio_poweramp_enable(false), ESP_OK);
  ASSERT_EQ(esp_io_expander_get_level(bsp_io_expander_init(), BSP_POWER_AMP_IO, &level), ESP_OK);
  EXPECT_EQ(level, 0u);
}

// The socket's connection threads are detached, so one can still be letting go of its tap
// while the process exits and static destructors run. That must not abort the process.
TEST(CodecDeathTest, LettingGoOfATapDuringExitDoesNotAbort) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        struct Quiet : preflash::audio::Tap {
          void format(preflash::audio::TapFormat) override {}
          void samples(const int16_t*, size_t) override {}
          void stop() override {}
        };
        static Quiet tap;
        // Registered before the codec's state is first built, so it runs after that state
        // would be destroyed, and holds the process there while the thread carries on.
        std::atexit([] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); });
        std::thread([] {
          for (;;) preflash::audio::remove_tap(preflash::audio::add_tap(&tap));
        }).detach();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        std::exit(0);
      },
      ::testing::ExitedWithCode(0), "");
}
