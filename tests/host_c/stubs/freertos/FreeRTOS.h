#pragma once
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define portMAX_DELAY ((TickType_t)0xFFFFFFFFu)
#define tskIDLE_PRIORITY 0
#define configSTACK_DEPTH_TYPE uint32_t
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
