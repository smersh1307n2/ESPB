#pragma once
#include "FreeRTOS.h"
typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, configSTACK_DEPTH_TYPE st,
                                     void *arg, UBaseType_t prio, TaskHandle_t *out) {
    (void)fn; (void)name; (void)st; (void)arg; (void)prio; if (out) *out = NULL; return pdFALSE;
}
static inline void vTaskDelete(TaskHandle_t t) { (void)t; }
static inline void vTaskDelay(TickType_t t) { (void)t; }
