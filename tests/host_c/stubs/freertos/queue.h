#pragma once
#include "FreeRTOS.h"
typedef void *QueueHandle_t;
static inline QueueHandle_t xQueueCreate(UBaseType_t n, UBaseType_t sz) { (void)n; (void)sz; return NULL; }
static inline BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t t) { (void)q; (void)item; (void)t; return pdFALSE; }
static inline BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t t) { (void)q; (void)item; (void)t; return pdFALSE; }
static inline void vQueueDelete(QueueHandle_t q) { (void)q; }
