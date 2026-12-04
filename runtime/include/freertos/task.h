#pragma once

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

struct tskTaskControlBlock;
typedef struct tskTaskControlBlock* TaskHandle_t;
typedef void (*TaskFunction_t)(void*);

#define tskNO_AFFINITY ((BaseType_t)0x7FFFFFFF)
#define tskIDLE_PRIORITY ((UBaseType_t)0)

// Every task is a host thread. The stack size, priority and core are accepted
// and ignored: the host scheduler decides.
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t task, const char* name, uint32_t stack_depth,
                                   void* parameter, UBaseType_t priority, TaskHandle_t* created,
                                   BaseType_t core_id);
static inline BaseType_t xTaskCreate(TaskFunction_t task, const char* name, uint32_t stack_depth,
                                     void* parameter, UBaseType_t priority,
                                     TaskHandle_t* created) {
  return xTaskCreatePinnedToCore(task, name, stack_depth, parameter, priority, created,
                                 tskNO_AFFINITY);
}

void vTaskDelay(TickType_t ticks);
// Sleeps until *previous_wake + increment, and moves *previous_wake there, so a loop keeps
// its period whatever each pass took. One running late doesn't sleep.
void vTaskDelayUntil(TickType_t* previous_wake, TickType_t increment);
TickType_t xTaskGetTickCount(void);

// A task can only delete itself, with its own handle or nullptr. As on the device,
// that ends it on the spot and its C++ destructors don't run. Any other handle aborts.
void vTaskDelete(TaskHandle_t task);

// The memory caps choose where a device puts the task's stack, which means nothing here.
static inline BaseType_t xTaskCreatePinnedToCoreWithCaps(TaskFunction_t task, const char* name,
                                                         uint32_t stack_depth, void* parameter,
                                                         UBaseType_t priority,
                                                         TaskHandle_t* created, BaseType_t core_id,
                                                         UBaseType_t caps) {
  (void)caps;
  return xTaskCreatePinnedToCore(task, name, stack_depth, parameter, priority, created, core_id);
}
static inline void vTaskDeleteWithCaps(TaskHandle_t task) { vTaskDelete(task); }

// The stack and control block are the caller's on a device; a host thread has its own, so
// they're only checked for. Either missing fails, as configASSERT would stop a device.
static inline TaskHandle_t xTaskCreateStaticPinnedToCore(TaskFunction_t task, const char* name,
                                                         uint32_t stack_depth, void* parameter,
                                                         UBaseType_t priority, StackType_t* stack,
                                                         StaticTask_t* control_block,
                                                         BaseType_t core_id) {
  TaskHandle_t created = NULL;
  if (!stack || !control_block) return NULL;
  if (xTaskCreatePinnedToCore(task, name, stack_depth, parameter, priority, &created, core_id) !=
      pdPASS) {
    return NULL;
  }
  return created;
}
static inline TaskHandle_t xTaskCreateStatic(TaskFunction_t task, const char* name,
                                             uint32_t stack_depth, void* parameter,
                                             UBaseType_t priority, StackType_t* stack,
                                             StaticTask_t* control_block) {
  return xTaskCreateStaticPinnedToCore(task, name, stack_depth, parameter, priority, stack,
                                       control_block, tskNO_AFFINITY);
}

TaskHandle_t xTaskGetCurrentTaskHandle(void);
// How much of a task's stack has never been used, in bytes, nullptr meaning the caller. A
// host thread's use can't be seen, so this is all of the stack the task declared, and
// app_main's is CONFIG_ESP_MAIN_TASK_STACK_SIZE.
UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t task);
char* pcTaskGetName(TaskHandle_t task);

BaseType_t xTaskNotifyGive(TaskHandle_t task);
void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t* task_woken);
uint32_t ulTaskNotifyTake(BaseType_t clear_count_on_exit, TickType_t ticks_to_wait);

#ifdef __cplusplus
}
#endif
