/* Host stand-in for FreeRTOS (app unit test only): simulated time.
 * camera_app: one task (app_model.c).  final_application (FINAL_APP): every
 * task, run as fibers by sim_rtos.c. */
#ifndef FREERTOS_H
#define FREERTOS_H
#include <stddef.h>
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
#define pdFAIL              0
#define configTICK_RATE_HZ  1000U
#define configMAX_PRIORITIES 8U
#define pdMS_TO_TICKS(ms)   ((TickType_t)(ms))
#define portTICK_PERIOD_MS  1U
#define portMAX_DELAY       UINT32_MAX
#define tskIDLE_PRIORITY    0U
#define portYIELD_FROM_ISR(x) ((void)(x))
BaseType_t xPortInstallInterruptHandler(uint8_t Id, XInterruptHandler Handler, void *Ref);
void       vPortEnableInterrupt(uint8_t Id);
size_t     xPortGetFreeHeapSize(void);
#endif
