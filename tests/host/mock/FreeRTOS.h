/* Mock of FreeRTOS.h for the host unit test of dsStream.c (only the types it needs). */
#ifndef MOCK_FREERTOS_H
#define MOCK_FREERTOS_H
#include <stddef.h>
#include <stdint.h>
typedef long          BaseType_t;
typedef unsigned long UBaseType_t;
typedef uint32_t      TickType_t;
#define pdTRUE                  1
#define pdFALSE                 0
#define pdPASS                  1
#define tskIDLE_PRIORITY        0
#define configMINIMAL_STACK_SIZE 128
#define configTICK_RATE_HZ      1000
#define pdMS_TO_TICKS(x)        ((TickType_t)(x))
#endif
