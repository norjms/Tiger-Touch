/* FreeRTOS on Linux: the subset Tiger Touch uses, mapped onto POSIX threads.
 *
 * Ticks are milliseconds (the firmware runs FreeRTOS at 1000 Hz), so
 * pdMS_TO_TICKS is the identity. Core pinning and memory capabilities are
 * accepted and ignored: a Raspberry Pi has one kind of memory and the kernel
 * schedules the threads. */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t BaseType_t;
typedef uint32_t UBaseType_t;
typedef uint32_t TickType_t;
typedef uint32_t StackType_t;

#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define portMAX_DELAY ((TickType_t)0xffffffffUL)
#define portTICK_PERIOD_MS 1
#define configTICK_RATE_HZ 1000
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTICKS_TO_MS(t) ((uint32_t)(t))
#define tskNO_AFFINITY (-1)
#define configASSERT(x) ((void)0)

/* Critical sections: a process-wide recursive lock stands in for the spinlock. */
typedef struct
{
    int unused;
} portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED {0}
void tt_critical_enter(void);
void tt_critical_exit(void);
#define taskENTER_CRITICAL(m) ((void)(m), tt_critical_enter())
#define taskEXIT_CRITICAL(m) ((void)(m), tt_critical_exit())
#define portENTER_CRITICAL(m) taskENTER_CRITICAL(m)
#define portEXIT_CRITICAL(m) taskEXIT_CRITICAL(m)

TickType_t xTaskGetTickCount(void);

#ifdef __cplusplus
}
#endif
