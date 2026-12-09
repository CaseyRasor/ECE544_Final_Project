/* Host stand-in for FreeRTOS (app unit test only): one task, simulated time. */
#ifndef FREERTOS_H
#define FREERTOS_H
#include <stdint.h>
typedef uint32_t      TickType_t;
typedef long          BaseType_t;
typedef unsigned long UBaseType_t;
typedef void         *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);
typedef void (*XInterruptHandler)(void *);
#define pdTRUE              1
#define pdFALSE             0
#define pdPASS              1
#define configTICK_RATE_HZ  1000U
#define pdMS_TO_TICKS(ms)   ((TickType_t)(ms))
#define portTICK_PERIOD_MS  1U
#define tskIDLE_PRIORITY    0U
#define portYIELD_FROM_ISR(x) ((void)(x))
BaseType_t xPortInstallInterruptHandler(uint8_t Id, XInterruptHandler Handler, void *Ref);
void       vPortEnableInterrupt(uint8_t Id);
#endif
