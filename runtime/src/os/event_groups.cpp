#include "freertos/event_groups.h"

#include <condition_variable>
#include <mutex>

#include "preflash/fail.h"
#include "preflash/tasks.h"
#include "ticks.h"

namespace {
constexpr EventBits_t kUsableBits = 0x00FFFFFF;
}

struct EventGroupDef_t {
  std::mutex mutex;
  std::condition_variable changed;
  EventBits_t bits = 0;
};

extern "C" {

EventGroupHandle_t xEventGroupCreate(void) { return new EventGroupDef_t(); }

void vEventGroupDelete(EventGroupHandle_t group) { delete group; }

EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits) {
  if (!group) preflash_unsupported("xEventGroupSetBits", "the event group handle is null");
  std::unique_lock<std::mutex> lock(group->mutex);
  group->bits |= bits & kUsableBits;
  const EventBits_t now = group->bits;
  lock.unlock();
  group->changed.notify_all();
  return now;
}

EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits) {
  if (!group) preflash_unsupported("xEventGroupClearBits", "the event group handle is null");
  std::lock_guard<std::mutex> lock(group->mutex);
  const EventBits_t before = group->bits;
  group->bits &= ~(bits & kUsableBits);
  return before;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, BaseType_t clear_on_exit,
                                BaseType_t wait_for_all, TickType_t ticks_to_wait) {
  if (!group) preflash_unsupported("xEventGroupWaitBits", "the event group handle is null");
  bits &= kUsableBits;
  std::unique_lock<std::mutex> lock(group->mutex);
  auto ready = [&] {
    const EventBits_t hit = group->bits & bits;
    return wait_for_all ? hit == bits : hit != 0;
  };
  if (!ready() && ticks_to_wait != 0) {
    preflash::Blocked blocked;
    if (ticks_to_wait == portMAX_DELAY) {
      group->changed.wait(lock, ready);
    } else {
      group->changed.wait_for(lock, preflash::ticks_to_duration(ticks_to_wait), ready);
    }
  }
  const EventBits_t result = group->bits;
  if (clear_on_exit && ready()) group->bits &= ~bits;
  return result;
}

}  // extern "C"
