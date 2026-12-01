#pragma once

#include "esp_bit_defs.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

struct EventGroupDef_t;
typedef struct EventGroupDef_t* EventGroupHandle_t;
// Only the low 24 bits are usable, as on the chip: the rest hold FreeRTOS's control flags.
typedef TickType_t EventBits_t;

EventGroupHandle_t xEventGroupCreate(void);
void vEventGroupDelete(EventGroupHandle_t group);
// Returns the bits as they are once these are set.
EventBits_t xEventGroupSetBits(EventGroupHandle_t group, EventBits_t bits);
// Returns the bits as they were before clearing.
EventBits_t xEventGroupClearBits(EventGroupHandle_t group, EventBits_t bits);
// Returns the bits when the wait ended: as they were before any clear on exit.
EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, BaseType_t clear_on_exit,
                                BaseType_t wait_for_all, TickType_t ticks_to_wait);

// FreeRTOS reads the bits by clearing none of them.
#define xEventGroupGetBits(group) xEventGroupClearBits((group), 0)

#ifdef __cplusplus
}
#endif
