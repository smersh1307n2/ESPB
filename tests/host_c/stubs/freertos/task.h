#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
static inline TickType_t *espb_host_fake_tick_ptr(void) {
    static TickType_t s_ticks = 0u;
    return &s_ticks;
}
static inline TickType_t xTaskGetTickCount(void) {
    return *espb_host_fake_tick_ptr();
}
static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, configSTACK_DEPTH_TYPE st,
                                     void *arg, UBaseType_t prio, TaskHandle_t *out) {
    (void)fn; (void)name; (void)st; (void)arg; (void)prio; if (out) *out = NULL; return pdFALSE;
}
static inline void vTaskDelete(TaskHandle_t t) { (void)t; }
static inline void vTaskDelay(TickType_t t) { *espb_host_fake_tick_ptr() += (t > 0u ? t : 1u); }
