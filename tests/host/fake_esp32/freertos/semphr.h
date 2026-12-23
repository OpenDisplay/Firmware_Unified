#pragma once

#include "FreeRTOS.h"

/* No other task gives one while a test takes it, so a take ends at once. */
typedef struct { BaseType_t given; } StaticSemaphore_t;
typedef StaticSemaphore_t *SemaphoreHandle_t;

static inline SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *s) { s->given = pdFALSE; return s; }
static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s) { s->given = pdTRUE; return s; }
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t s) { s->given = pdTRUE; return pdTRUE; }
static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks)
{
    const BaseType_t given = s->given;
    (void)ticks;
    s->given = pdFALSE;
    return given;
}
static inline BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    (void)woken;
    return xSemaphoreGive(s);
}
