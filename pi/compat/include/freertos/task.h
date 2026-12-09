#pragma once

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tt_task *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg,
                                   UBaseType_t prio, TaskHandle_t *out, BaseType_t core);
#define xTaskCreate(fn, name, stack, arg, prio, out) xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, -1)

/* The calling thread's handle (NULL for a thread this layer did not start). */
TaskHandle_t xTaskGetCurrentTaskHandle(void);

/* vTaskDelete(NULL) ends the calling thread. Deleting another task marks it to
 * end where it next blocks in vTaskSuspend; Tiger Touch only deletes tasks that
 * have finished their work and suspended themselves. */
void vTaskDelete(TaskHandle_t t);
void vTaskSuspend(TaskHandle_t t);
void vTaskDelay(TickType_t ticks);
const char *pcTaskGetName(TaskHandle_t t);

/* Direct-to-task notifications, used as a counting semaphore. */
BaseType_t xTaskNotifyGive(TaskHandle_t t);
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);

UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t t);

#ifdef __cplusplus
}
#endif
