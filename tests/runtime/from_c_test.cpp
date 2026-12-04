#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

#include <unistd.h>

#include "nvs_flash.h"

extern "C" int from_c_static_mutex(void);
extern "C" int32_t from_c_setting(const char* key, int32_t fallback, int32_t store);

namespace fs = std::filesystem;

TEST(FromC, AStaticMutexWorks) { EXPECT_EQ(from_c_static_mutex(), 0); }

TEST(FromC, AnIntegerSettingFallsBackThenKeepsWhatWasStored) {
  const fs::path dir = fs::temp_directory_path() / ("preflash_from_c_" + std::to_string(::getpid()));
  fs::remove_all(dir);
  setenv("PREFLASH_STATE", dir.c_str(), 1);
  ASSERT_EQ(nvs_flash_init(), ESP_OK);
  EXPECT_EQ(from_c_setting("brightness", 80, 55), 80);
  EXPECT_EQ(from_c_setting("brightness", 80, 80), 55);
  nvs_flash_deinit();
  fs::remove_all(dir);
}
