#include <gtest/gtest.h>

#include <atomic>
#include <thread>

#include "freertos/event_groups.h"

namespace {

TEST(EventGroups, SetBitsWakesAWaiterForAny) {
  EventGroupHandle_t group = xEventGroupCreate();
  std::atomic<EventBits_t> got{0};
  std::thread waiter([&] { got = xEventGroupWaitBits(group, 0x3, pdFALSE, pdFALSE, portMAX_DELAY); });
  // Set until the waiter has seen it: it may not have started waiting yet.
  while (got == 0) {
    xEventGroupSetBits(group, 0x2);
    std::this_thread::yield();
  }
  waiter.join();
  EXPECT_TRUE(got & 0x2);
  vEventGroupDelete(group);
}

TEST(EventGroups, WaitForAllNeedsEveryBit) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0x1);
  const EventBits_t got = xEventGroupWaitBits(group, 0x3, pdFALSE, pdTRUE, 50);
  EXPECT_FALSE(got & 0x2);
  EXPECT_EQ(xEventGroupGetBits(group), 0x1u);
  vEventGroupDelete(group);
}

TEST(EventGroups, WaitForAllWakesOnceTheLastBitArrives) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0x1);
  std::thread setter([&] { xEventGroupSetBits(group, 0x2); });
  const EventBits_t got = xEventGroupWaitBits(group, 0x3, pdFALSE, pdTRUE, portMAX_DELAY);
  setter.join();
  EXPECT_EQ(got & 0x3, 0x3u);
  vEventGroupDelete(group);
}

TEST(EventGroups, ClearOnExitClearsOnlyTheBitsWaitedFor) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0x7);
  const EventBits_t got = xEventGroupWaitBits(group, 0x3, pdTRUE, pdFALSE, 10);
  EXPECT_EQ(got, 0x7u);
  EXPECT_EQ(xEventGroupGetBits(group), 0x4u);
  vEventGroupDelete(group);
}

TEST(EventGroups, ClearOnExitLeavesBitsOnTimeout) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0x1);
  EXPECT_EQ(xEventGroupWaitBits(group, 0x2, pdTRUE, pdFALSE, 10), 0x1u);
  EXPECT_EQ(xEventGroupGetBits(group), 0x1u);
  vEventGroupDelete(group);
}

TEST(EventGroups, SetAndClearReturnTheBitsBefore) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0x5);
  EXPECT_EQ(xEventGroupClearBits(group, 0x1), 0x5u);
  EXPECT_EQ(xEventGroupGetBits(group), 0x4u);
  vEventGroupDelete(group);
}

TEST(EventGroups, OnlyTwentyFourBitsAreUsable) {
  EventGroupHandle_t group = xEventGroupCreate();
  xEventGroupSetBits(group, 0xFF000000u);
  EXPECT_EQ(xEventGroupGetBits(group), 0u);
  vEventGroupDelete(group);
}

TEST(EventGroups, ZeroTicksPollsWithoutBlocking) {
  EventGroupHandle_t group = xEventGroupCreate();
  EXPECT_EQ(xEventGroupWaitBits(group, 0x1, pdFALSE, pdFALSE, 0), 0u);
  xEventGroupSetBits(group, 0x1);
  EXPECT_EQ(xEventGroupWaitBits(group, 0x1, pdFALSE, pdFALSE, 0), 0x1u);
  vEventGroupDelete(group);
}

}  // namespace
