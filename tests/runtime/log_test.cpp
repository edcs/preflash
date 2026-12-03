#include <gtest/gtest.h>

#include <string>

#include "esp_log.h"

namespace {

std::string logged(const char* tag, esp_log_level_t level) {
  testing::internal::CaptureStdout();
  esp_log_write(level, tag, "hello");
  return testing::internal::GetCapturedStdout();
}

class Log : public ::testing::Test {
 protected:
  void TearDown() override { esp_log_level_set("*", ESP_LOG_INFO); }
};

}  // namespace

TEST_F(Log, ATagCanBeSilenced) {
  esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
  EXPECT_EQ(logged("HTTP_CLIENT", ESP_LOG_ERROR), "");
  EXPECT_NE(logged("other", ESP_LOG_ERROR).find("other: hello"), std::string::npos);
  EXPECT_EQ(esp_log_level_get("HTTP_CLIENT"), ESP_LOG_NONE);
  EXPECT_EQ(esp_log_level_get("other"), ESP_LOG_INFO);
}

TEST_F(Log, ATagsLevelLetsThroughWhatIsAtOrBelowIt) {
  esp_log_level_set("net", ESP_LOG_WARN);
  EXPECT_NE(logged("net", ESP_LOG_WARN).find("W ("), std::string::npos);
  EXPECT_EQ(logged("net", ESP_LOG_INFO), "");
}

TEST_F(Log, StarSetsTheDefaultAndForgetsTags) {
  esp_log_level_set("net", ESP_LOG_NONE);
  esp_log_level_set("*", ESP_LOG_ERROR);
  EXPECT_EQ(logged("other", ESP_LOG_WARN), "");
  EXPECT_NE(logged("net", ESP_LOG_ERROR).find("net: hello"), std::string::npos);
  EXPECT_EQ(esp_log_level_get("net"), ESP_LOG_ERROR);
}

TEST_F(Log, LevelsAboveInfoStayQuiet) {
  esp_log_level_set("net", ESP_LOG_VERBOSE);
  EXPECT_EQ(logged("net", ESP_LOG_DEBUG), "");
}
