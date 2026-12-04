// What ESP-IDF's HTTP server needs from the FreeRTOS and compiler headers.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>

// ESP-IDF code reaches the diagnostic macros through esp_err.h.
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

TEST(ServerStandIns, IdlePriorityAndCapsComeWithTheTaskHeader) {
  EXPECT_EQ(tskIDLE_PRIORITY, 0);
  // The server's default config names these without including esp_heap_caps.h.
  EXPECT_EQ(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, (1 << 11) | (1 << 2));
}

TEST(ServerStandIns, ATaskMadeWithCapsRunsAndDeletesItself) {
  static std::atomic<int> reached{0};
  static std::atomic<bool> ran_on{false};
  reached = 0;
  ran_on = false;
  auto body = [](void*) {
    reached = 1;
    vTaskDeleteWithCaps(xTaskGetCurrentTaskHandle());
    ran_on = true;
  };
  TaskHandle_t handle = nullptr;
  ASSERT_EQ(xTaskCreatePinnedToCoreWithCaps(body, "httpd", 4096, nullptr, tskIDLE_PRIORITY + 5,
                                            &handle, tskNO_AFFINITY,
                                            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            pdPASS);
  EXPECT_NE(handle, nullptr);
  const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (reached == 0 && std::chrono::steady_clock::now() < give_up) vTaskDelay(1);
  ASSERT_EQ(reached, 1);
  vTaskDelay(pdMS_TO_TICKS(20));
  EXPECT_FALSE(ran_on);
}

TEST(ServerStandIns, DiagnosticMacrosCompile) {
  ESP_COMPILER_DIAGNOSTIC_PUSH_IGNORE("-Wunused-variable")
  int unused = 0;
  ESP_COMPILER_DIAGNOSTIC_POP("-Wunused-variable")
  SUCCEED();
}
