#include <pthread.h>
#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "esp_timer.h"
#include "freertos/task.h"
#include "preflash/crash.h"
#include "preflash/fail.h"
#include "preflash/tasks.h"
#include "preflash/trace.h"
#include "ticks.h"

// A task is a detached thread that owns one notification count. Blocks are
// never freed, even once a task has deleted itself: a handle must stay valid for
// as long as anyone holds it.
struct tskTaskControlBlock {
  std::string name;
  uint32_t stack = 0;  // as firmware declared it: a host thread has its own
  std::atomic<bool> blocked{false};
  std::mutex mutex;
  std::condition_variable wake;
  uint32_t notifications = 0;
};

namespace {

thread_local tskTaskControlBlock* t_self = nullptr;

// Threads that weren't made by xTaskCreate (app_main's) get a block on first use.
tskTaskControlBlock* current_task() {
  if (!t_self) t_self = new tskTaskControlBlock;
  return t_self;
}

struct Registry {
  std::mutex mutex;
  std::vector<tskTaskControlBlock*> tasks;
};

Registry& registry() {
  static Registry* r = new Registry;  // never destroyed: tasks outlive static destructors
  return *r;
}

void forget_task(tskTaskControlBlock* block) {
  preflash::crash::leave_task();
  if (preflash::trace::on()) {
    preflash::trace::note(preflash::trace::Stream::Task, block->name.c_str(), "delete", "");
  }
  Registry& r = registry();
  std::lock_guard<std::mutex> lock(r.mutex);
  r.tasks.erase(std::remove(r.tasks.begin(), r.tasks.end(), block), r.tasks.end());
}

}  // namespace

namespace preflash {

Blocked::Blocked() {
  if (t_self) t_self->blocked.store(true, std::memory_order_relaxed);
}

Blocked::~Blocked() {
  if (t_self) t_self->blocked.store(false, std::memory_order_relaxed);
}

std::vector<TaskInfo> task_list() {
  Registry& r = registry();
  std::lock_guard<std::mutex> lock(r.mutex);
  std::vector<TaskInfo> list;
  list.reserve(r.tasks.size());
  for (const tskTaskControlBlock* block : r.tasks) {
    list.push_back({block->name, block->blocked.load(std::memory_order_relaxed) ? "blocked" : "running",
                    block->stack});
  }
  return list;
}

}  // namespace preflash

extern "C" {

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t task, const char* name, uint32_t stack, void* parameter,
                                   UBaseType_t, TaskHandle_t* created, BaseType_t) {
  if (!task) return pdFAIL;
  auto* block = new tskTaskControlBlock;
  if (name) block->name = name;
  block->stack = stack;
  // Set before the thread starts, so the task can see its own handle.
  if (created) *created = block;
  {
    Registry& r = registry();
    std::lock_guard<std::mutex> lock(r.mutex);
    r.tasks.push_back(block);
  }
  // Before the thread starts, which could otherwise be deleted before this row is written.
  if (preflash::trace::on()) {
    preflash::trace::note(preflash::trace::Stream::Task, block->name.c_str(), "create",
                          "stack " + std::to_string(stack));
  }
  try {
    std::thread([task, parameter, block] {
      t_self = block;
      preflash::crash::enter_task(block->name.c_str());
      task(parameter);
      forget_task(block);
    }).detach();
  } catch (const std::system_error&) {
    if (created) *created = nullptr;
    forget_task(block);
    delete block;
    return pdFAIL;
  }
  return pdPASS;
}

TickType_t xTaskGetTickCount(void) {
  return static_cast<TickType_t>(esp_timer_get_time() * configTICK_RATE_HZ / 1000000);
}

void vTaskDelayUntil(TickType_t* previous_wake, TickType_t increment) {
  const TickType_t wake = *previous_wake + increment;
  *previous_wake = wake;
  const TickType_t left = wake - xTaskGetTickCount();
  // Unsigned, so a wake time already gone shows as a huge number.
  if (left != 0 && left <= increment) {
    preflash::Blocked blocked;
    std::this_thread::sleep_for(preflash::ticks_to_duration(left));
  }
}

void vTaskDelay(TickType_t ticks) {
  // FreeRTOS treats a zero delay as a yield; sleeping for zero may not reschedule.
  if (ticks == 0) {
    std::this_thread::yield();
    return;
  }
  preflash::Blocked blocked;
  std::this_thread::sleep_for(preflash::ticks_to_duration(ticks));
}

void vTaskDelete(TaskHandle_t task) {
  // A host thread can't be stopped from outside without leaving its locks held.
  if (task && task != current_task()) {
    preflash_unsupported("vTaskDelete", "a task can only delete itself");
  }
  // Also lets go of the thread's place in the crash handler's list.
  forget_task(current_task());
#ifdef __linux__
  // glibc's pthread_exit unwinds the stack and runs the task's destructors, which FreeRTOS
  // never does, so the thread ends by the raw system call instead. glibc never learns it has
  // gone, so its stack isn't reclaimed: each self-deleted task leaks one, freed by the exec
  // at the next restart.
  syscall(SYS_exit, 0);
  __builtin_unreachable();
#else
  // Ends the thread here without unwinding it, as FreeRTOS would.
  pthread_exit(nullptr);
#endif
}

TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current_task(); }

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task) {
  tskTaskControlBlock* block = task ? task : current_task();
  if (block->stack != 0) return block->stack;
  // Only app_main's thread has no declared stack.
#ifdef CONFIG_ESP_MAIN_TASK_STACK_SIZE
  return CONFIG_ESP_MAIN_TASK_STACK_SIZE;
#else
  return 3584;  // ESP-IDF's default
#endif
}

char* pcTaskGetName(TaskHandle_t task) {
  return (task ? task : current_task())->name.data();
}

BaseType_t xTaskNotifyGive(TaskHandle_t task) {
  if (!task) preflash_unsupported("xTaskNotifyGive", "the task handle is null");
  {
    std::lock_guard<std::mutex> lock(task->mutex);
    ++task->notifications;
  }
  task->wake.notify_one();
  return pdPASS;
}

void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t* task_woken) {
  if (!task) preflash_unsupported("vTaskNotifyGiveFromISR", "the task handle is null");
  if (task_woken) *task_woken = pdFALSE;
  xTaskNotifyGive(task);
}

uint32_t ulTaskNotifyTake(BaseType_t clear_count_on_exit, TickType_t ticks_to_wait) {
  tskTaskControlBlock* self = current_task();
  std::unique_lock<std::mutex> lock(self->mutex);
  auto ready = [self] { return self->notifications > 0; };
  preflash::Blocked blocked;
  if (ticks_to_wait == portMAX_DELAY) {
    self->wake.wait(lock, ready);
  } else {
    self->wake.wait_for(lock, preflash::ticks_to_duration(ticks_to_wait), ready);
  }
  const uint32_t before = self->notifications;
  if (before > 0) self->notifications = clear_count_on_exit ? 0 : before - 1;
  return before;
}

}  // extern "C"
