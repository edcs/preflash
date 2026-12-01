#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>

#include "esp_psram.h"

// The suite's board names no PSRAM.
TEST(Psram, NoneWhenTheBoardHasNone) {
  EXPECT_EQ(esp_psram_get_size(), 0u);
  EXPECT_FALSE(esp_psram_is_initialized());
}

// The board loads once per process, so this runs in a process of its own, which
// rewrites its own copy of the suite's board file to give it PSRAM. The parent's
// environment removes that file on teardown.
TEST(Psram, ReportsTheBoardsSize) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        const char* path = std::getenv("PREFLASH_BOARD");
        std::ofstream(path) << R"({"name": "Test", "display": {"width": 16, "height": 8},
                                   "i2c": [], "audio_codec": "none", "psram_bytes": 8388608,
                                   "backlight": {"pin": 4, "active_low": true}})";
        if (esp_psram_get_size() != 8388608u) _exit(1);
        if (!esp_psram_is_initialized()) _exit(2);
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
  GTEST_FLAG_SET(death_test_style, "fast");
}
