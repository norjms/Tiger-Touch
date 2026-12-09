#pragma once

#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct tt_sem *SemaphoreHandle_t;
typedef struct
{
    void *slot[16];
} StaticSemaphore_t;

SemaphoreHandle_t xSemaphoreCreateMutex(void);
SemaphoreHandle_t xSemaphoreCreateRecursiveMutex(void);
SemaphoreHandle_t xSemaphoreCreateBinary(void);
SemaphoreHandle_t xSemaphoreCreateCounting(UBaseType_t max, UBaseType_t initial);
#define xSemaphoreCreateMutexStatic(buf) ((void)(buf), xSemaphoreCreateMutex())
#define xSemaphoreCreateBinaryStatic(buf) ((void)(buf), xSemaphoreCreateBinary())
void vSemaphoreDelete(SemaphoreHandle_t s);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
#define xSemaphoreTakeRecursive(s, t) xSemaphoreTake(s, t)
#define xSemaphoreGiveRecursive(s) xSemaphoreGive(s)
#define xSemaphoreGiveFromISR(s, w) xSemaphoreGive(s)

#ifdef __cplusplus
}
#endif
